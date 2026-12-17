"""Deployment-independent ROS discovery generation at container startup."""
import json
import subprocess
from pathlib import Path
from xml.etree import ElementTree as xml

import pytest

from scripts.lib import ros_discovery as discovery


@pytest.mark.parametrize("rmw", (*discovery.FAST_DDS, "rmw_cyclonedds_cpp", "rmw_zenoh_cpp"))
def test_rmw_selection_keeps_loopback_generated(tmp_path, rmw):
    result = discovery.configure(((), None), {"RMW_IMPLEMENTATION": rmw}, tmp_path)
    assert result.status["scope"] == "loopback"
    assert result.status["shm"] == "off"
    assert result.environment["ROS_AUTOMATIC_DISCOVERY_RANGE"] == "SYSTEM_DEFAULT"
    assert result.starts_router == (rmw == "rmw_zenoh_cpp")
    if result.starts_router:
        router = json.loads(Path(result.environment["ZENOH_ROUTER_CONFIG_URI"]).read_text())
        assert router["listen"]["endpoints"] == ["tcp/127.0.0.1:7447"]
        assert router["connect"]["endpoints"] == []
    elif rmw in discovery.FAST_DDS:
        profile = Path(result.environment["FASTDDS_DEFAULT_PROFILES_FILE"]).read_text()
        assert "<useBuiltinTransports>false</useBuiltinTransports>" in profile
        assert "<type>UDPv4</type>" in profile
        assert "SHM" not in profile
    else:
        profile = (tmp_path / "cyclonedds.xml").read_text()
        assert "<AllowMulticast>false</AllowMulticast>" in profile
        assert 'address="127.0.0.1"' in profile


@pytest.mark.parametrize(("rmw", "variable", "mount_value"), [
    ("rmw_fastrtps_cpp", "FASTDDS_DEFAULT_PROFILES_FILE", "/tmp/manyforge-discovery/fastdds.xml"),
    ("rmw_cyclonedds_cpp", "CYCLONEDDS_URI", "file:///tmp/manyforge-discovery/cyclonedds.xml"),
    ("rmw_zenoh_cpp", "ZENOH_SESSION_CONFIG_URI", "/tmp/manyforge-discovery/client.json"),
])
def test_medkit_uses_owner_only_current_session_files(tmp_path, rmw, variable, mount_value):
    directory = tmp_path / "current" / "ros-discovery"
    directory.parent.mkdir()
    generated = discovery.configure(((), None), {"RMW_IMPLEMENTATION": rmw}, directory)
    assert discovery.medkit_environment(generated, directory, "42") == {
        "RMW_IMPLEMENTATION": rmw,
        "ROS_DOMAIN_ID": "42",
        "ROS_AUTOMATIC_DISCOVERY_RANGE": "SYSTEM_DEFAULT",
        variable: mount_value,
    }
    assert all(path.stat().st_mode & 0o777 == 0o400 for path in directory.iterdir())
    assert str(directory) in generated.environment[variable]


def test_medkit_excludes_manual_discovery_variables(tmp_path):
    generated = discovery.configure(
        ((), None), {"ROS_DISCOVERY_SERVER": "10.0.0.1:11811"}, tmp_path
    )
    assert discovery.medkit_environment(generated, tmp_path, "42") == {}


@pytest.mark.parametrize("key", discovery.MANUAL_VARIABLES)
def test_explicit_profile_variable_takes_precedence(tmp_path, key):
    environment = {"RMW_IMPLEMENTATION": "rmw_zenoh_cpp", key: ""}
    result = discovery.configure(((), None), environment, tmp_path)
    assert result.status["mode"] == "manual-env"
    assert result.environment == {}
    assert not result.starts_router
    assert list(tmp_path.iterdir()) == []


def _only_service_wait(path):
    root = xml.parse(path).getroot()
    assert [child.tag.rsplit("}", 1)[-1] for child in root] == ["data_writer"]
    assert root.find(".//{*}max_blocking_time/{*}sec").text == "2"


def test_manual_env_fast_dds_gets_only_the_service_wait_profile(tmp_path):
    environment = {"RMW_IMPLEMENTATION": "rmw_fastrtps_cpp", "ROS_STATIC_PEERS": "10.0.0.7"}
    result = discovery.configure(((), None), environment, tmp_path)
    assert result.status["mode"] == "manual-env"
    assert result.environment == {"FASTDDS_DEFAULT_PROFILES_FILE": str(tmp_path / "fastdds.xml")}
    _only_service_wait(tmp_path / "fastdds.xml")


@pytest.mark.parametrize("key", ["FASTDDS_DEFAULT_PROFILES_FILE", "FASTRTPS_DEFAULT_PROFILES_FILE"])
def test_manual_env_user_profile_file_is_left_untouched(tmp_path, key):
    result = discovery.configure(((), None), {"RMW_IMPLEMENTATION": "rmw_fastrtps_cpp", key: "/own.xml"}, tmp_path)
    assert result.environment == {}
    assert list(tmp_path.iterdir()) == []


def test_fast_profile_keeps_both_families_and_collapses_aliases(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "_resolve", lambda _: ("192.168.10.7", "2001:db8::7"))
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: ("192.168.10.2", "2001:db8::2"))
    result = discovery.configure((("host1", "alias"), "eth0"), {}, tmp_path)
    assert result.status["peers"] == ["192.168.10.7", "2001:db8::7"]
    assert result.status["duplicates_collapsed"] is True
    assert "duplicate resolved addresses collapsed" in result.summary()
    profile = xml.parse(tmp_path / "fastdds.xml")
    values = [tag.text for tag in profile.iter() if tag.tag.endswith("}address")]
    for address in ("127.0.0.1", "::1", "192.168.10.2", "2001:db8::2", "192.168.10.7", "2001:db8::7"):
        assert address in values
    # Only the interim service-reply wait is added to the default profiles.
    service = [w for w in profile.getroot() if w.tag.endswith("}data_writer") and w.get("profile_name") == "service"]
    assert len(service) == 1
    assert service[0].find(".//{*}max_blocking_time/{*}sec").text == "2"
    assert [c.tag.rsplit("}", 1)[-1] for c in service[0].iter()] == [
        "data_writer", "qos", "reliability", "max_blocking_time", "sec", "nanosec"]


def test_zenoh_router_connects_to_peer_routers_and_sessions_use_local_router(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: ("192.168.10.2",))
    result = discovery.configure((("192.168.10.7",), "eth0"),
                                 {"RMW_IMPLEMENTATION": "rmw_zenoh_cpp"}, tmp_path)
    router = json.loads((tmp_path / "router.json").read_text())
    session = json.loads((tmp_path / "client.json").read_text())
    assert router["listen"]["endpoints"] == ["tcp/127.0.0.1:7447", "tcp/192.168.10.2:7447"]
    assert router["connect"]["endpoints"] == ["tcp/192.168.10.7:7447#iface=eth0"]
    assert session["connect"]["endpoints"] == ["tcp/127.0.0.1:7447"]
    assert result.starts_router


def test_cyclone_refuses_a_dual_family_peer_list(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "_resolve", lambda _: ("192.168.10.7", "2001:db8::7"))
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: ("192.168.10.2", "2001:db8::2"))
    with pytest.raises(discovery.RosDiscoverySettingsError, match="both IPv4 and IPv6"):
        discovery.configure((("host1",), "eth0"), {"RMW_IMPLEMENTATION": "rmw_cyclonedds_cpp"}, tmp_path)


@pytest.mark.parametrize(("transport", "address", "peer", "seeds"), [
    ("udp", "192.168.10.2", "192.168.10.7", ["192.168.10.2", "192.168.10.7"]),
    ("udp6", "2001:db8::2", "2001:db8::7", ["[2001:db8::2]", "[2001:db8::7]"]),
])
def test_cyclone_peer_mode_binds_and_seeds_the_cell_interface(tmp_path, monkeypatch, transport, address, peer, seeds):
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: (address,))
    discovery.configure(((peer,), "eth0"), {"RMW_IMPLEMENTATION": "rmw_cyclonedds_cpp"}, tmp_path)
    profile = xml.parse(tmp_path / "cyclonedds.xml")
    assert profile.findtext(".//{*}Transport") == transport
    assert profile.findtext(".//{*}AllowMulticast") == "false"
    assert [element.attrib["address"] for element in profile.iterfind(".//{*}NetworkInterface")] == [address]
    assert [element.attrib["Address"] for element in profile.iterfind(".//{*}Peer")] == seeds


def test_known_isaac_host_must_be_in_the_generated_peer_set(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: ("192.168.10.2",))
    with pytest.raises(discovery.RosDiscoverySettingsError, match="192.168.10.8"):
        discovery.configure((("192.168.10.7",), "eth0"), {}, tmp_path, isaac_host="192.168.10.8")
    result = discovery.configure((("192.168.10.7",), "eth0"),
                                 {"ROS_STATIC_PEERS": "192.168.10.8"},
                                 tmp_path, isaac_host="192.168.10.8")
    assert result.status["scope"] == "manual"


def test_a_refusal_names_its_member_and_problem_as_the_typed_line(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: ("192.168.10.2",))
    with pytest.raises(discovery.RosDiscoverySettingsError) as error:
        discovery.configure((("192.168.10.7",), "eth0"), {}, tmp_path, isaac_host="192.168.10.8")
    assert json.loads(error.value.refusal_json()) == {
        "code": "site_settings_ros_discovery_invalid", "producer": "workbench",
        "details": {"problem": {"path": "ros_discovery.allowed_peers", "problem": "invalid_value"}},
    }


def test_manual_variables_override_a_missing_site_interface(tmp_path, monkeypatch):
    def missing(_):
        raise discovery.RosDiscoverySettingsError("interface 'eth9' not found")
    monkeypatch.setattr(discovery, "interface_addresses", missing)
    environment = {"ROS_STATIC_PEERS": "192.168.10.7"}
    result = discovery.configure((("192.168.10.7",), "eth9"), environment, tmp_path)
    assert result.status["mode"] == "manual-env"
    assert set(result.environment) <= {"FASTDDS_DEFAULT_PROFILES_FILE"}  # only the service wait


def test_dual_stack_isaac_host_is_admitted_by_one_listed_family(tmp_path, monkeypatch):
    monkeypatch.setattr(discovery, "interface_addresses", lambda _: ("192.168.10.2",))
    monkeypatch.setattr(discovery, "_resolve",
                        lambda name: ("192.168.10.8", "2001:db8::8") if name == "isaac" else (name,))
    result = discovery.configure((("192.168.10.8",), "eth0"), {"RMW_IMPLEMENTATION": "rmw_cyclonedds_cpp"},
                                 tmp_path, isaac_host="isaac")
    assert result.status["peers"] == ["192.168.10.8"]


def test_medkit_entrypoint_refuses_manual_discovery_before_starting_ros(tmp_path):
    manual = discovery.configure(
        ((), None), {"ROS_DISCOVERY_SERVER": "10.0.0.1:11811"}, tmp_path
    )
    settings = tmp_path / "environment.json"
    settings.write_text(json.dumps(discovery.medkit_environment(manual, tmp_path, "42")))
    script = Path(__file__).resolve().parents[1] / "manyforge_medkit_adapter/medkit/entrypoint.sh"
    # Run only the discovery step, without ROS setup or any sidecar processes.
    step = script.read_text().split("discovery=/tmp/manyforge-discovery/environment.json\n", 1)[1]
    step = step.split('eval "$variables"', 1)[0]
    result = subprocess.run(
        ["bash", "-ec", 'discovery="$1"\n' + step, "medkit", str(settings)],
        text=True, capture_output=True, check=False,
    )
    assert result.returncode == 78
    assert json.loads(result.stderr) == {"code": "medkit_manual_discovery_unsupported"}
    assert not result.stdout
