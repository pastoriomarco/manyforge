"""The session's ROS configuration, generated once at start-up (OD-672)."""
import json
import shlex
import os
import subprocess
from pathlib import Path
from xml.etree import ElementTree as xml

import pytest

from scripts.lib import ros_discovery as discovery

ROOT = Path(__file__).resolve().parents[1]
RosSetting = discovery.run_session.RosSetting
site_ros = discovery.run_session.site_ros
RMW = {"fast_dds": "rmw_fastrtps_cpp", "cyclone_dds": "rmw_cyclonedds_cpp", "zenoh": "rmw_zenoh_cpp"}
LISTED = {"discovery": "listed_hosts", "hosts": ["192.168.10.7"], "interface": "eth0"}


def _site(**ros):
    return site_ros({"schema": "manyforge.site.v4", "ros": ros})


def _listed(monkeypatch, middleware="fast_dds", hosts=("192.168.10.7",), local=("192.168.10.2",)):
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: local)
    return RosSetting(middleware, 0, "listed_hosts", hosts, "eth0")


def _json(path):
    return json.loads(Path(path).read_text())


def _override(text):
    """ZENOH_CONFIG_OVERRIDE as key path -> value (rmw_zenoh: `key=json5;...`)."""
    return {key: json.loads(value) for key, value in (item.split("=", 1) for item in text.split(";"))}


# -- the site's `ros` section --------------------------------------------------------------------------------------

def test_an_absent_section_or_member_takes_the_defaults():
    # The shipped default is plain ROS (OD-672 amended): it works out of the box, also with several machines.
    assert site_ros({"schema": "manyforge.site.v3"}) == RosSetting("fast_dds", 0, "ros_default", (), None)
    assert not site_ros({"schema": "manyforge.site.v3"}).discovery_written
    assert not _site(middleware="zenoh").discovery_written
    assert _site(discovery="ros_default").discovery_written
    assert _site() == RosSetting()
    assert _site(middleware="zenoh", domain_id=42, discovery="ros_default") == RosSetting("zenoh", 42, "ros_default")
    assert _site(**LISTED) == RosSetting("fast_dds", 0, "listed_hosts", ("192.168.10.7",), "eth0")


@pytest.mark.parametrize(("site", "path", "problem"), [
    ({"schema": "manyforge.site.v3", "ros": {}}, "ros", "not_allowed"),
    ({"schema": "manyforge.site.v4", "ros": []}, "ros", "wrong_type"),
    ({"schema": "manyforge.site.v4", "ros": {"allowed_peers": []}}, "ros.allowed_peers", "unknown_member"),
    ({"schema": "manyforge.site.v4", "ros": {"middleware": "rmw_fastrtps_cpp"}}, "ros.middleware", "invalid_value"),
    ({"schema": "manyforge.site.v4", "ros": {"middleware": 1}}, "ros.middleware", "wrong_type"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "SUBNET"}}, "ros.discovery", "invalid_value"),
    ({"schema": "manyforge.site.v4", "ros": {"domain_id": 233}}, "ros.domain_id", "out_of_range"),
    ({"schema": "manyforge.site.v4", "ros": {"domain_id": 1.5}}, "ros.domain_id", "out_of_range"),
    ({"schema": "manyforge.site.v4", "ros": {"domain_id": True}}, "ros.domain_id", "wrong_type"),
    ({"schema": "manyforge.site.v4", "ros": {"hosts": ["a"], "interface": "eth0"}}, "ros.hosts", "not_allowed"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "ros_default", "interface": "eth0"}},
     "ros.interface", "not_allowed"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "listed_hosts", "interface": "eth0"}},
     "ros.hosts", "missing"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "listed_hosts", "hosts": ["a"]}},
     "ros.interface", "missing"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "listed_hosts", "hosts": [], "interface": "eth0"}},
     "ros.hosts", "invalid_value"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "listed_hosts", "hosts": "a", "interface": "eth0"}},
     "ros.hosts", "wrong_type"),
    # IPv4 or global IPv6, one family.
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "listed_hosts", "hosts": ["fe80::7"], "interface": "eth0"}},
     "ros.hosts", "invalid_value"),
    ({"schema": "manyforge.site.v4", "ros": {"discovery": "listed_hosts", "hosts": ["192.168.10.7", "b", "2001:db8::7"],
                                             "interface": "eth0"}}, "ros.hosts", "invalid_value"),
])
def test_a_wrong_section_is_refused_typed_before_ros_starts(site, path, problem):
    with pytest.raises(discovery.RosDiscoverySettingsError) as error:
        site_ros(site)
    assert json.loads(error.value.refusal_json()) == {
        "code": "site_settings_ros_discovery_invalid", "producer": "workbench",
        "details": {"problem": {"path": path, "problem": problem}},
    }


def test_the_replaced_section_is_an_unknown_member():
    with pytest.raises(ValueError, match="unknown fields: ros_discovery"):
        discovery.run_session.site_disk_limits({"schema": "manyforge.site.v3", "ros_discovery": {"allowed_peers": []}})


# -- each middleware x each discovery choice ----------------------------------------------------------------------

@pytest.mark.parametrize("middleware", RMW)
def test_this_host_generates_loopback_only(tmp_path, middleware):
    result = discovery.configure(RosSetting(middleware, 5, "this_host"), {}, tmp_path)
    rmw = RMW[middleware]
    assert result.status == {
        "discovery": "this_host", "rmw": rmw, "domain_id": 5, "hosts": [], "peers": [], "interface": None,
        "shm": "off", "duplicates_collapsed": False, "peer_kits": []}
    assert result.environment["RMW_IMPLEMENTATION"] == rmw
    assert result.environment["ROS_DOMAIN_ID"] == "5"
    assert result.environment["ROS_AUTOMATIC_DISCOVERY_RANGE"] == "SYSTEM_DEFAULT"
    assert result.starts_router == (middleware == "zenoh")
    if middleware == "zenoh":
        router_env = (tmp_path / "router.env").read_text().splitlines()
        assert router_env[:3] == [
            "RMW_IMPLEMENTATION=rmw_zenoh_cpp", "ROS_DOMAIN_ID=5", "ROS_AUTOMATIC_DISCOVERY_RANGE=SYSTEM_DEFAULT"]
        assert len(router_env) == 4 and router_env[3].startswith("ZENOH_CONFIG_OVERRIDE=")
        # Only these keys: rmw_zenoh's own default configuration keeps everything else (timestamping).
        assert _override(router_env[3].split("=", 1)[1]) == {
            "scouting/multicast/enabled": False, "transport/shared_memory/enabled": False, "mode": "router",
            "listen/endpoints": ["tcp/127.0.0.1:7447"], "connect/endpoints": []}
        assert _override(result.environment["ZENOH_CONFIG_OVERRIDE"]) == {
            "scouting/multicast/enabled": False, "transport/shared_memory/enabled": False, "mode": "client",
            "connect/endpoints": ["tcp/127.0.0.1:7447"]}
        assert not {"ZENOH_ROUTER_CONFIG_URI", "ZENOH_SESSION_CONFIG_URI"} & set(result.environment)
        assert not list(tmp_path.glob("*.json5")) and not (tmp_path / "client.json").exists()
    elif middleware == "fast_dds":
        profile = Path(result.environment["FASTDDS_DEFAULT_PROFILES_FILE"]).read_text()
        assert "<useBuiltinTransports>false</useBuiltinTransports>" in profile
        assert "<type>UDPv4</type>" in profile and "SHM" not in profile
        assert "<type>SHM</type>" in (tmp_path / "fastdds-components.xml").read_text()
    else:
        profile = (tmp_path / "cyclonedds.xml").read_text()
        assert "<AllowMulticast>false</AllowMulticast>" in profile
        assert 'address="127.0.0.1"' in profile
    assert not (tmp_path / "peer-kits").exists()
    assert _json(tmp_path / "status.json") == result.status
    assert "discovery=this host only" in result.summary()
    shell = subprocess.run(["bash", "-c", '. "$1"; echo "$RMW_IMPLEMENTATION $ROS_DOMAIN_ID"', "bash",
                            str(tmp_path / "cell.env.sh")], text=True, capture_output=True, check=True)
    assert shell.stdout.split() == [rmw, "5"]


@pytest.mark.parametrize("middleware", RMW)
def test_ros_default_is_plain_ros_with_subnet_discovery(tmp_path, middleware):
    result = discovery.configure(RosSetting(middleware, 3, "ros_default"), {}, tmp_path)
    rmw = RMW[middleware]
    assert result.status["discovery"] == "ros_default"
    assert result.environment["ROS_AUTOMATIC_DISCOVERY_RANGE"] == "SUBNET"
    assert result.environment["RMW_IMPLEMENTATION"] == rmw
    # No generated discovery profile; Fast DDS keeps only the socket sizes and the interim service reply wait.
    assert not {"CYCLONEDDS_URI", "ZENOH_ROUTER_CONFIG_URI", "ZENOH_SESSION_CONFIG_URI"} & set(result.environment)
    if middleware == "fast_dds":
        root = xml.parse(result.environment["FASTDDS_DEFAULT_PROFILES_FILE"]).getroot()
        assert [child.tag.rsplit("}", 1)[-1] for child in root] == ["participant", "data_writer"]
        assert result.status["shm"] == "on"
    else:
        assert "FASTDDS_DEFAULT_PROFILES_FILE" not in result.environment
    # rmw_zenoh needs a router: the cell runs it with rmw_zenoh's default configuration.
    assert result.starts_router == (middleware == "zenoh")
    if result.starts_router:
        assert (tmp_path / "router.env").read_text().splitlines() == [
            "RMW_IMPLEMENTATION=rmw_zenoh_cpp", "ROS_DOMAIN_ID=3", "ROS_AUTOMATIC_DISCOVERY_RANGE=SUBNET"]
    # The medkit sidecar and the component containers join the same plain ROS graph.
    assert _json(tmp_path / "environment.json")["ROS_AUTOMATIC_DISCOVERY_RANGE"] == "SUBNET"
    assert _json(tmp_path / "component-environment.json")["ROS_DOMAIN_ID"] == "3"


def test_ros_default_fast_dds_reports_shared_memory_off_with_udp_builtin_transports(tmp_path):
    result = discovery.configure(RosSetting(discovery="ros_default"), {"FASTDDS_BUILTIN_TRANSPORTS": "UDPv4"}, tmp_path)
    assert result.status["shm"] == "off"


@pytest.mark.parametrize("middleware", RMW)
def test_listed_hosts_generates_peer_mode_and_one_kit_per_host(tmp_path, monkeypatch, middleware):
    setting = _listed(monkeypatch, middleware, hosts=("192.168.10.7", "192.168.10.9"))
    result = discovery.configure(setting, {}, tmp_path)
    assert result.status["discovery"] == "listed_hosts"
    assert result.status["hosts"] == ["192.168.10.7", "192.168.10.9"]
    assert result.status["peers"] == ["192.168.10.7", "192.168.10.9"]
    assert result.status["peer_kits"] == ["192.168.10.7", "192.168.10.9"]
    assert "listed hosts 192.168.10.7, 192.168.10.9 on eth0" in result.summary()
    assert "peer kits: peer-kits/192.168.10.7, peer-kits/192.168.10.9" in result.summary()
    kit = tmp_path / "peer-kits/192.168.10.7"
    lines = (kit / "ros.env.sh").read_text().splitlines()
    assert f"export RMW_IMPLEMENTATION={RMW[middleware]}" in lines
    assert "export ROS_DOMAIN_ID=0" in lines
    assert "export ROS_AUTOMATIC_DISCOVERY_RANGE=SYSTEM_DEFAULT" in lines
    assert any(line.startswith("unset ") and "ROS_STATIC_PEERS" in line for line in lines)
    if middleware == "fast_dds":
        assert 'export FASTDDS_DEFAULT_PROFILES_FILE="$kit/fastdds.xml"' in lines
        profile = xml.parse(kit / "fastdds.xml")
        allowed = [tag.text for tag in profile.iterfind(".//{*}interfaceWhiteList/{*}address")]
        seeds = [tag.text for tag in profile.iterfind(".//{*}initialPeersList//{*}address")]
        assert allowed == ["127.0.0.1", "192.168.10.7"]
        # This host, then the other listed host: the roles mirrored.
        assert seeds == ["127.0.0.1", "192.168.10.2", "192.168.10.9"]
    elif middleware == "cyclone_dds":
        assert 'export CYCLONEDDS_URI="file://$kit/cyclonedds.xml"' in lines
        profile = xml.parse(kit / "cyclonedds.xml")
        assert [e.attrib["address"] for e in profile.iterfind(".//{*}NetworkInterface")] == ["192.168.10.7"]
        assert [e.attrib["Address"] for e in profile.iterfind(".//{*}Peer")] == [
            "192.168.10.7", "192.168.10.2", "192.168.10.9"]
    else:
        session = next(line for line in lines if line.startswith("export ZENOH_CONFIG_OVERRIDE="))
        assert _override(shlex.split(session.split("=", 1)[1])[0])["connect/endpoints"] == ["tcp/127.0.0.1:7447"]
        command = shlex.split(next(line for line in lines if "rmw_zenohd" in line).removeprefix("#"))
        assert command[1:] == ["ros2", "run", "rmw_zenoh_cpp", "rmw_zenohd"]
        router = _override(command[0].removeprefix("ZENOH_CONFIG_OVERRIDE="))
        assert router["listen/endpoints"] == ["tcp/127.0.0.1:7447", "tcp/192.168.10.7:7447"]
        assert router["connect/endpoints"] == ["tcp/192.168.10.2:7447", "tcp/192.168.10.9:7447"]
        assert sorted(path.name for path in kit.iterdir()) == ["ros.env.sh"]
    assert all(path.stat().st_mode & 0o777 == 0o400 for path in kit.iterdir())


def test_a_peer_kit_sets_up_a_shell_from_any_folder(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "_resolve", lambda _: ("192.168.10.7",))
    discovery.configure(_listed(monkeypatch, hosts=("laptop",)), {"ROS_DOMAIN_ID": "9"}, tmp_path)
    kit = tmp_path / "peer-kits/laptop"
    result = subprocess.run(
        ["bash", "-c", 'source "$1"; echo "$RMW_IMPLEMENTATION $ROS_DOMAIN_ID $FASTDDS_DEFAULT_PROFILES_FILE '
                       '$FASTRTPS_DEFAULT_PROFILES_FILE ${ROS_STATIC_PEERS-unset}"', "bash", str(kit / "ros.env.sh")],
        env={**os.environ, "ROS_STATIC_PEERS": "10.0.0.1"}, cwd="/", text=True, capture_output=True, check=True)
    # Both names: Fast DDS 2 (Jazzy, Isaac Sim's bundled ROS) reads FASTRTPS_DEFAULT_PROFILES_FILE.
    assert result.stdout.split() == ["rmw_fastrtps_cpp", "9", str(kit / "fastdds.xml"), str(kit / "fastdds.xml"),
                                     "unset"]


def test_dual_stack_names_use_ipv4_and_aliases_collapse(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "_resolve", lambda _: ("192.168.10.7", "2001:db8::7"))
    setting = _listed(monkeypatch, hosts=("host1", "alias"), local=("192.168.10.2", "2001:db8::2", "fe80::2"))
    result = discovery.configure(setting, {}, tmp_path)
    assert result.status["peers"] == ["192.168.10.7"]
    assert result.status["duplicates_collapsed"] is True
    assert "duplicate resolved addresses collapsed" in result.summary()
    profile = xml.parse(tmp_path / "fastdds.xml")
    values = [tag.text for tag in profile.iter() if tag.tag.endswith("}address")]
    assert set(values) == {"127.0.0.1", "192.168.10.2", "192.168.10.7"}
    # Only the interim service-reply wait is added to the default profiles.
    service = [w for w in profile.getroot() if w.tag.endswith("}data_writer") and w.get("profile_name") == "service"]
    assert len(service) == 1
    assert service[0].find(".//{*}max_blocking_time/{*}sec").text == "2"
    assert [c.tag.rsplit("}", 1)[-1] for c in service[0].iter()] == [
        "data_writer", "qos", "reliability", "max_blocking_time", "sec", "nanosec"]


def test_zenoh_router_connects_to_listed_routers_and_sessions_use_local_router(tmp_path, monkeypatch):
    result = discovery.configure(_listed(monkeypatch, "zenoh"), {}, tmp_path)
    router = _override(result.router_override)
    session = _override(result.environment["ZENOH_CONFIG_OVERRIDE"])
    assert router["listen/endpoints"] == ["tcp/127.0.0.1:7447", "tcp/192.168.10.2:7447"]
    assert router["connect/endpoints"] == ["tcp/192.168.10.7:7447#iface=eth0"]
    assert session["connect/endpoints"] == ["tcp/127.0.0.1:7447"]
    assert result.starts_router


@pytest.mark.parametrize("middleware", RMW)
@pytest.mark.parametrize("addresses", [{"v4": ("192.168.10.7",), "v6": ("2001:db8::8",)},
                                       {"v4": ("fe80::7",), "v6": ("2001:db8::8",)}])
def test_hosts_of_no_common_family_or_link_local_only_are_refused(tmp_path, monkeypatch, middleware, addresses):
    monkeypatch.setattr(discovery, "_resolve", lambda name: addresses[name])
    setting = _listed(monkeypatch, middleware, hosts=("v4", "v6"), local=("192.168.10.2", "2001:db8::2"))
    with pytest.raises(discovery.RosDiscoverySettingsError, match="one family|all to global IPv6") as error:
        discovery.configure(setting, {}, tmp_path)
    assert error.value.path == "ros.hosts"


def test_global_ipv6_hosts_skip_link_local_interface_addresses(tmp_path, monkeypatch):
    setting = _listed(monkeypatch, "zenoh", hosts=("2001:db8::7",), local=("192.168.10.2", "fe80::2", "2001:db8::2"))
    result = discovery.configure(setting, {}, tmp_path)
    router = _override(result.router_override)
    assert router["listen/endpoints"] == ["tcp/127.0.0.1:7447", "tcp/[2001:db8::2]:7447"]
    assert router["connect/endpoints"] == ["tcp/[2001:db8::7]:7447#iface=eth0"]
    assert _override(result.environment["ZENOH_CONFIG_OVERRIDE"])["connect/endpoints"] == ["tcp/127.0.0.1:7447"]


def test_an_interface_without_an_address_of_the_hosts_family_is_refused(tmp_path, monkeypatch):
    setting = _listed(monkeypatch, hosts=("2001:db8::7",), local=("192.168.10.2", "fe80::2"))
    with pytest.raises(discovery.RosDiscoverySettingsError, match="no IPv6 global address") as error:
        discovery.configure(setting, {}, tmp_path)
    assert error.value.path == "ros.interface"


def test_component_fast_dds_profile_advertises_shared_memory_and_keeps_udp_restricted(tmp_path, monkeypatch):
    discovery.configure(_listed(monkeypatch), {}, tmp_path)
    own = xml.parse(tmp_path / "fastdds.xml").getroot()
    components = xml.parse(tmp_path / "fastdds-components.xml").getroot()
    assert [tag.text for tag in components.iterfind(".//{*}transport_descriptor/{*}type")] == ["SHM", "UDPv4"]
    assert [tag.text for tag in components.iterfind(".//{*}interfaceWhiteList/{*}address")] == [
        "127.0.0.1", "192.168.10.2"]
    # Fast DDS advertises user data on every transport only without a default unicast locator list.
    assert components.find(".//{*}defaultUnicastLocatorList") is None
    assert [tag.text for tag in components.iterfind(".//{*}metatrafficUnicastLocatorList//{*}address")] == [
        "127.0.0.1", "192.168.10.2"]
    assert [tag.text for tag in components.iterfind(".//{*}initialPeersList//{*}address")] == [
        "127.0.0.1", "192.168.10.7"]
    # The cell's own processes: UDP only, explicit user-data locators.
    assert [tag.text for tag in own.iterfind(".//{*}transport_descriptor/{*}type")] == ["UDPv4"]
    assert own.find(".//{*}defaultUnicastLocatorList") is not None


@pytest.mark.parametrize(("transport", "address", "peer", "seeds"), [
    ("udp", "192.168.10.2", "192.168.10.7", ["192.168.10.2", "192.168.10.7"]),
    ("udp6", "2001:db8::2", "2001:db8::7", ["[2001:db8::2]", "[2001:db8::7]"]),
])
def test_cyclone_listed_hosts_binds_and_seeds_the_cell_interface(tmp_path, monkeypatch, transport, address, peer,
                                                                 seeds):
    discovery.configure(_listed(monkeypatch, "cyclone_dds", hosts=(peer,), local=(address,)), {}, tmp_path)
    profile = xml.parse(tmp_path / "cyclonedds.xml")
    assert profile.findtext(".//{*}Transport") == transport
    assert profile.findtext(".//{*}AllowMulticast") == "false"
    assert [element.attrib["address"] for element in profile.iterfind(".//{*}NetworkInterface")] == [address]
    assert [element.attrib["Address"] for element in profile.iterfind(".//{*}Peer")] == seeds


# -- middleware and domain: the operator's variables win -----------------------------------------------------------

def test_operator_rmw_and_domain_take_precedence_over_the_site(tmp_path):
    result = discovery.configure(RosSetting("zenoh", 4), {"RMW_IMPLEMENTATION": "rmw_cyclonedds_cpp",
                                                          "ROS_DOMAIN_ID": "17"}, tmp_path)
    assert (result.status["rmw"], result.status["domain_id"]) == ("rmw_cyclonedds_cpp", 17)
    assert not result.starts_router


def test_the_operator_domain_is_used_as_its_canonical_decimal(tmp_path, monkeypatch):
    result = discovery.configure(_listed(monkeypatch, "zenoh", hosts=("laptop",)), {"ROS_DOMAIN_ID": "007"}, tmp_path)
    assert result.environment["ROS_DOMAIN_ID"] == "7" and result.status["domain_id"] == 7
    assert "ROS_DOMAIN_ID=7" in (tmp_path / "router.env").read_text().splitlines()
    assert "export ROS_DOMAIN_ID=7" in (tmp_path / "peer-kits/laptop/ros.env.sh").read_text().splitlines()
    assert _json(tmp_path / "component-environment.json")["ROS_DOMAIN_ID"] == "7"


@pytest.mark.parametrize(("name", "value", "problem"), [
    ("ROS_DOMAIN_ID", "233", "out_of_range"), ("ROS_DOMAIN_ID", "-1", "out_of_range"),
    ("ROS_DOMAIN_ID", " 7", "out_of_range"), ("ROS_DOMAIN_ID", "seven", "out_of_range"),
    ("RMW_IMPLEMENTATION", "rmw_fastrtps_dynamic_cpp", "invalid_value"),
    ("RMW_IMPLEMENTATION", "rmw_connextdds", "invalid_value"),
])
def test_an_operator_value_outside_the_shipped_choices_is_refused_typed(tmp_path, name, value, problem):
    with pytest.raises(discovery.RosDiscoverySettingsError) as error:
        discovery.configure(RosSetting(), {name: value}, tmp_path)
    assert json.loads(error.value.refusal_json())["details"] == {"problem": {"path": name, "problem": problem}}
    assert error.value.code == "site_settings_ros_discovery_invalid"


# -- ROS_AUTOMATIC_DISCOVERY_RANGE: only the operator's value is manual --------------------------------------------

@pytest.mark.parametrize(("value", "shm"), [("SUBNET", "unknown"), ("LOCALHOST", "on"), ("OFF", "unknown"),
                                            ("SYSTEM_DEFAULT", "unknown")])
def test_an_explicit_discovery_range_is_manual_and_kept_exactly(tmp_path, value, shm):
    result = discovery.configure(RosSetting(discovery="listed_hosts", hosts=("x",), interface="eth9"),
                                 {"ROS_AUTOMATIC_DISCOVERY_RANGE": value}, tmp_path)
    assert result.status["discovery"] == "manual"
    assert result.status["shm"] == shm
    # Kept for the cell's processes, also over a ROS setup sourced later, and for the component containers.
    assert result.environment["ROS_AUTOMATIC_DISCOVERY_RANGE"] == value
    assert _json(tmp_path / "component-environment.json")["ROS_AUTOMATIC_DISCOVERY_RANGE"] == value
    # medkit joins only a configuration this session wrote.
    assert _json(tmp_path / "environment.json") == {}
    assert ("enables Fast DDS shared memory" in result.summary()) == (value == "LOCALHOST")


def test_an_absent_discovery_range_follows_the_site(tmp_path):
    result = discovery.configure(RosSetting(discovery="this_host"), {}, tmp_path)
    assert result.status["discovery"] == "this_host"


def test_the_shipped_default_is_plain_ros_and_the_start_up_line_says_to_restrict_it(tmp_path):
    shipped = discovery.configure(RosSetting(), {}, tmp_path / "a")
    assert shipped.status["discovery"] == "ros_default"
    assert shipped.environment["ROS_AUTOMATIC_DISCOVERY_RANGE"] == "SUBNET"
    assert "discovery=whole subnet (ROS default) |" in shipped.summary()
    assert ("(default: unrestricted; restrict for production, see docs/operations/DEVELOPMENT_WORKBENCH.md"
            "#taking-a-cell-to-production-ros-network)") in shipped.summary()
    zenoh = discovery.configure(RosSetting("zenoh"), {}, tmp_path / "z")
    assert "discovery=ROS default (router listens on all interfaces; no multicast scouting)" in zenoh.summary()
    assert "restrict for production" in zenoh.summary()
    written = discovery.configure(RosSetting(discovery="ros_default", discovery_written=True), {}, tmp_path / "b")
    assert "restrict for production" not in written.summary()


@pytest.mark.parametrize("key", discovery.MANUAL_VARIABLES)
def test_explicit_profile_variable_takes_precedence(tmp_path, key):
    environment = {"RMW_IMPLEMENTATION": "rmw_zenoh_cpp", key: ""}
    result = discovery.configure(RosSetting("zenoh"), environment, tmp_path)
    assert result.status["discovery"] == "manual"
    assert not result.starts_router
    assert set(result.environment) - {"RMW_IMPLEMENTATION", "ROS_DOMAIN_ID", *discovery.MANUAL_VALUES} == set()
    assert sorted(path.name for path in tmp_path.iterdir()) == [
        "cell.env.sh", "component-environment.json", "environment.json", "status.json"]


def _only_service_wait(path):
    root = xml.parse(path).getroot()
    assert [child.tag.rsplit("}", 1)[-1] for child in root] == ["participant", "data_writer"]
    assert root.find(".//{*}sendSocketBufferSize").text == root.find(".//{*}listenSocketBufferSize").text == "4194304"
    assert root.find(".//{*}max_blocking_time/{*}sec").text == "2"


def test_manual_fast_dds_gets_only_the_service_wait_profile(tmp_path):
    environment = {"RMW_IMPLEMENTATION": "rmw_fastrtps_cpp", "ROS_STATIC_PEERS": "10.0.0.7"}
    result = discovery.configure(RosSetting(), environment, tmp_path)
    assert result.status["discovery"] == "manual"
    assert result.environment == {
        "RMW_IMPLEMENTATION": "rmw_fastrtps_cpp", "ROS_DOMAIN_ID": "0", "ROS_STATIC_PEERS": "10.0.0.7",
        "FASTDDS_DEFAULT_PROFILES_FILE": str(tmp_path / "fastdds.xml")}
    _only_service_wait(tmp_path / "fastdds.xml")
    assert _json(tmp_path / "component-environment.json") == {
        "RMW_IMPLEMENTATION": "rmw_fastrtps_cpp", "ROS_DOMAIN_ID": "0", "ROS_STATIC_PEERS": "10.0.0.7",
        "FASTDDS_DEFAULT_PROFILES_FILE": "/tmp/manyforge-discovery/fastdds.xml"}


@pytest.mark.parametrize("key", ["FASTDDS_DEFAULT_PROFILES_FILE", "FASTRTPS_DEFAULT_PROFILES_FILE"])
def test_manual_user_profile_file_is_left_untouched(tmp_path, key):
    result = discovery.configure(RosSetting(), {"RMW_IMPLEMENTATION": "rmw_fastrtps_cpp", key: "/own.xml"}, tmp_path)
    assert "FASTDDS_DEFAULT_PROFILES_FILE" not in result.environment
    assert not (tmp_path / "fastdds.xml").exists()
    # A file on this host never reaches a container.
    assert "/own.xml" not in (tmp_path / "component-environment.json").read_text()


def test_manual_variables_override_a_missing_site_interface(tmp_path, monkeypatch):
    def missing(_):
        raise discovery.RosDiscoverySettingsError("interface 'eth9' not found")
    monkeypatch.setattr(discovery, "interface_addresses", missing)
    result = discovery.configure(RosSetting(discovery="listed_hosts", hosts=("192.168.10.7",), interface="eth9"),
                                 {"ROS_STATIC_PEERS": "192.168.10.7"}, tmp_path)
    assert result.status["discovery"] == "manual"


# -- the containers and the router get the same configuration ------------------------------------------------------

@pytest.mark.parametrize(("middleware", "variable", "mount_value"), [
    ("fast_dds", "FASTDDS_DEFAULT_PROFILES_FILE", "/tmp/manyforge-discovery/fastdds.xml"),
    ("cyclone_dds", "CYCLONEDDS_URI", "file:///tmp/manyforge-discovery/cyclonedds.xml"),
    ("zenoh", "ZENOH_CONFIG_OVERRIDE", None),
])
def test_containers_use_owner_only_current_session_files(tmp_path, middleware, variable, mount_value):
    directory = tmp_path / "current" / "ros-discovery"
    directory.parent.mkdir()
    generated = discovery.configure(RosSetting(middleware, 42, "this_host"), {}, directory)
    client = {
        "RMW_IMPLEMENTATION": RMW[middleware], "ROS_DOMAIN_ID": "42",
        "ROS_AUTOMATIC_DISCOVERY_RANGE": "SYSTEM_DEFAULT",
        # Zenoh's setting is a value, the same in every process; the DDS ones name a mounted file.
        variable: mount_value or generated.environment[variable],
    }
    assert _json(directory / "environment.json") == client
    components = _json(directory / "component-environment.json")
    if middleware == "fast_dds":
        # The component containers share the host's IPC namespace: their profile adds shared memory (OD-345).
        assert components == {**client, variable: "/tmp/manyforge-discovery/fastdds-components.xml"}
    else:
        assert components == client
    assert set(components) <= set(discovery.CONTAINER_VARIABLES)
    assert all(path.stat().st_mode & 0o777 == 0o400 for path in directory.iterdir() if path.is_file())
    if mount_value:
        assert str(directory) in generated.environment[variable]
    assert str(tmp_path) not in json.dumps(components)


# -- Isaac split launch ---------------------------------------------------------------------------------------------

def test_known_isaac_host_must_be_among_the_listed_hosts(tmp_path, monkeypatch):
    with pytest.raises(discovery.RosDiscoverySettingsError, match="192.168.10.8") as error:
        discovery.configure(_listed(monkeypatch), {}, tmp_path / "a", isaac_host="192.168.10.8")
    assert (error.value.path, error.value.problem) == ("ros.hosts", "invalid_value")
    with pytest.raises(discovery.RosDiscoverySettingsError, match="listed_hosts"):
        discovery.configure(RosSetting(discovery="this_host"), {}, tmp_path / "b", isaac_host="192.168.10.8")
    manual = discovery.configure(RosSetting(), {"ROS_STATIC_PEERS": "192.168.10.8"}, tmp_path / "c",
                                 isaac_host="192.168.10.8")
    assert manual.status["discovery"] == "manual"
    plain = discovery.configure(RosSetting(), {}, tmp_path / "d", isaac_host="192.168.10.8")
    assert plain.status["discovery"] == "ros_default"


def test_dual_stack_isaac_host_is_admitted_by_one_listed_family(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "_resolve",
                        lambda name: ("192.168.10.8", "2001:db8::8") if name == "isaac" else (name,))
    result = discovery.configure(_listed(monkeypatch, "cyclone_dds", hosts=("192.168.10.8",)), {}, tmp_path,
                                 isaac_host="isaac")
    assert result.status["peers"] == ["192.168.10.8"]


# -- medkit ---------------------------------------------------------------------------------------------------------

def test_medkit_entrypoint_refuses_manual_discovery_before_starting_ros(tmp_path):
    discovery.configure(RosSetting(), {"ROS_DISCOVERY_SERVER": "10.0.0.1:11811"}, tmp_path)
    script = ROOT / "manyforge_medkit_adapter/medkit/entrypoint.sh"
    # Run only the discovery step, without ROS setup or any sidecar processes.
    step = script.read_text().split("discovery=/tmp/manyforge-discovery/environment.json\n", 1)[1]
    step = step.split('eval "$variables"', 1)[0]
    result = subprocess.run(
        ["bash", "-ec", 'discovery="$1"\n' + step, "medkit", str(tmp_path / "environment.json")],
        text=True, capture_output=True, check=False,
    )
    assert result.returncode == 78
    assert json.loads(result.stderr) == {"code": "medkit_manual_discovery_unsupported"}
    assert not result.stdout


# -- the image entrypoint: a ROS setup's default is not the operator's input ----------------------------------------

def _entrypoint_range(tmp_path, environment):
    distro = tmp_path / "ros/fake"
    distro.mkdir(parents=True)
    # The worst case of the ros_environment hook: it sets the value whatever the operator gave.
    (distro / "setup.bash").write_text("export ROS_AUTOMATIC_DISCOVERY_RANGE=SUBNET\n")
    script = (ROOT / "docker-entrypoint.ros-jazzy-full.sh").read_text()
    script = script.replace("/opt/ros/", f"{tmp_path}/ros/").replace(' /usr -name', ' "$MANYFORGE_VENV" -name')
    entrypoint = tmp_path / "entrypoint.sh"
    entrypoint.write_text(script)
    base = {"PATH": os.environ["PATH"], "ROS_DISTRO": "fake", "MANYFORGE_VENV": str(tmp_path / "venv"),
            "MANYFORGE_BUILD_DIR": str(tmp_path / "build")}
    result = subprocess.run(
        ["bash", str(entrypoint), "bash", "-c", 'echo "${ROS_AUTOMATIC_DISCOVERY_RANGE-<unset>}"'],
        env={**base, **environment}, text=True, capture_output=True, check=True)
    return result.stdout.strip()


@pytest.mark.parametrize(("environment", "seen"), [
    ({}, "<unset>"),
    ({"ROS_AUTOMATIC_DISCOVERY_RANGE": "LOCALHOST"}, "LOCALHOST"),
    ({"ROS_AUTOMATIC_DISCOVERY_RANGE": "SUBNET"}, "SUBNET"),
    ({"ROS_AUTOMATIC_DISCOVERY_RANGE": "OFF"}, "OFF"),
    ({"ROS_AUTOMATIC_DISCOVERY_RANGE": ""}, ""),
])
def test_entrypoint_keeps_the_operators_discovery_range_or_its_absence(tmp_path, environment, seen):
    assert _entrypoint_range(tmp_path, environment) == seen


# -- socket buffers and the host's limits --------------------------------------------------------------------------

def test_generated_profiles_request_4_mib_socket_buffers(tmp_path):
    fast = discovery.configure(RosSetting("fast_dds", 5, "this_host"), {}, tmp_path / "f")
    profile = Path(fast.environment["FASTDDS_DEFAULT_PROFILES_FILE"]).read_text()
    assert "<sendBufferSize>4194304</sendBufferSize>" in profile
    assert "<receiveBufferSize>4194304</receiveBufferSize>" in profile
    discovery.configure(RosSetting("cyclone_dds", 5, "this_host"), {}, tmp_path / "c")
    assert '<SocketReceiveBufferSize max="4096KiB"' in (tmp_path / "c" / "cyclonedds.xml").read_text()


@pytest.mark.parametrize("middleware, rmem, wmem, noted", [
    ("fast_dds", 212992, 4194304, True), ("cyclone_dds", 212992, 4194304, True), ("cyclone_dds", 4194304, 212992, False),
    ("fast_dds", 4194304, 8388608, False), ("zenoh", 212992, 212992, False)])
def test_small_host_udp_buffers_are_noted_at_start_up(tmp_path, middleware, rmem, wmem, noted):
    limits = tmp_path / "net-core"
    limits.mkdir()
    (limits / "rmem_max").write_text(f"{rmem}\n")
    (limits / "wmem_max").write_text(f"{wmem}\n")
    for choice in ("ros_default", "this_host"):
        result = discovery.configure(RosSetting(middleware, 5, choice), {}, tmp_path / choice, host_limits=limits)
        assert ("Host UDP buffers are small" in result.summary()) == noted
    if noted:
        assert (f"net.core.rmem_max={rmem}" in result.summary()) == (rmem < 4194304)
        assert (f"net.core.wmem_max={wmem}" in result.summary()) == (wmem < 4194304 and middleware == "fast_dds")
        assert "DEVELOPMENT_WORKBENCH.md#host-udp-buffers" in result.summary()
    absent = discovery.configure(RosSetting(), {}, tmp_path / "x", host_limits=tmp_path / "missing")
    assert "Host UDP buffers" not in absent.summary()
