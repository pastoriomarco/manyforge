"""Hermetic tests of manifest generation, the entity topics and the stream
merger."""

from __future__ import annotations

import json
from pathlib import Path

from manyforge_medkit_adapter.ids import SYSTEM_ENTITY_ID
from manyforge_medkit_adapter.manifest import build_manifest, process_entity_id, write_manifest
from manyforge_medkit_adapter.stream import ShellMerger, control_url
from manyforge_medkit_adapter.topics import (
    COMPONENT_CONFIGURATION_SCHEMA,
    COMPONENT_STATE_SCHEMA,
    EntityTopics,
    applied_identity,
)


def _graph(components=("arm", "gripper.1"), units=("arm_driver",), revision="graph.1") -> dict:
    return {
        "schema_version": "manyforge.manager_graph_projection.v2",
        "graph_revision": revision,
        "retained_bundle_id": "bundle.1",
        "cell_graph": {
            "cell_id": "cell-a",
            "graph_revision": revision,
            "controllable_components": [
                {"controllable_component_id": c, "component_type_id": "robot", "runtime_unit_ids": []}
                for c in components
            ],
            "runtime_units": [
                {"runtime_unit_id": u, "runtime_profile_id": "ros2_control", "configuration": {}}
                for u in units
            ],
        },
    }


def test_manifest_from_the_applied_cell():
    manifest = build_manifest(_graph())
    assert manifest["manifest_version"] == "1.0"
    assert manifest["areas"] == [{"id": "cell-a", "name": "cell-a", "description": "ManyForge cell"}]
    ids = [row["id"] for row in manifest["components"]]
    assert ids == [SYSTEM_ENTITY_ID, "arm", "_" + b"gripper.1".hex()]
    assert all(row["external"] is True and row["area"] == "cell-a" for row in manifest["components"])
    assert manifest["apps"] == [
        {
            "id": process_entity_id("arm_driver"),
            "name": "arm_driver",
            "category": "ros2_control",
            "is_located_on": SYSTEM_ENTITY_ID,
            "external": True,
        }
    ]
    # Process ids never equal a component id.
    assert process_entity_id("arm") != "arm"


def test_manifest_written_atomically_and_only_on_change(tmp_path: Path):
    path = tmp_path / "manifest.yaml"
    assert write_manifest(path, build_manifest(_graph()))
    assert json.loads(path.read_text())["metadata"]["version"] == "graph.1"
    assert not write_manifest(path, build_manifest(_graph()))
    assert write_manifest(path, build_manifest(_graph(components=("arm",), revision="graph.2")))
    assert [p.name for p in tmp_path.iterdir()] == ["manifest.yaml"]


class _Publisher:
    def __init__(self, topic: str, latched: bool) -> None:
        self.topic, self.latched, self.subscribers, self.sent = topic, latched, 0, []

    def get_subscription_count(self) -> int:
        return self.subscribers

    def publish(self, text: str) -> None:
        self.sent.append(json.loads(text))


class _Factory:
    def __init__(self) -> None:
        self.live: dict[str, _Publisher] = {}

    def create(self, topic: str, *, latched: bool) -> _Publisher:
        self.live[topic] = _Publisher(topic, latched)
        return self.live[topic]

    def destroy(self, publisher: _Publisher) -> None:
        del self.live[publisher.topic]


def _shell(arm_lifecycle: str = "enabled", observed: int = 1) -> dict:
    return {
        "runtime": {
            "sections": {
                "manager": {
                    "payload": {
                        "cell_id": "cell-a",
                        "manager_ready": True,
                        "active": {"graph_revision": "graph.1", "retained_bundle_id": "bundle.1"},
                        "runtime": {
                            "observed_units": [
                                {"runtime_unit_id": "arm_driver", "converged": True, "report_age_ns": observed}
                            ]
                        },
                    }
                }
            }
        },
        "component_state": [
            {"component_id": "arm", "lifecycle": arm_lifecycle, "observed_at_ns": observed}
        ],
        "cell_latch": {"latched": False, "causes": []},
        "run_readiness": {"can_execute": True, "blocked_reasons": []},
    }


def test_configuration_topics_are_latched_and_written_at_apply():
    factory = _Factory()
    topics = EntityTopics(factory)
    topics.configure(_graph())
    configuration = factory.live["/manyforge/components/arm/configuration"]
    assert configuration.latched
    assert configuration.sent[0]["schema_version"] == COMPONENT_CONFIGURATION_SCHEMA
    assert configuration.sent[0]["configuration"]["controllable_component_id"] == "arm"
    assert factory.live["/manyforge/cell/configuration"].sent[0]["cell_id"] == "cell-a"
    assert "/manyforge/processes/arm_driver/configuration" in factory.live
    assert f"/manyforge/components/_{b'gripper.1'.hex()}/state" in factory.live

    # Apply of a changed cell: removed entities lose their topics, kept ones
    # republish (a late subscriber reads the newest latched value).
    topics.configure(_graph(components=("arm",), revision="graph.2"))
    assert f"/manyforge/components/_{b'gripper.1'.hex()}/configuration" not in factory.live
    assert [frame["graph_revision"] for frame in configuration.sent] == ["graph.1", "graph.2"]


def test_state_frames_only_while_subscribed_and_only_on_change():
    factory = _Factory()
    topics = EntityTopics(factory)
    topics.configure(_graph())
    topics.update(_shell())
    topics.update(_shell("fault"))
    assert topics.frames_built == 0

    arm = factory.live["/manyforge/components/arm/state"]
    arm.subscribers = 1
    topics.update(_shell("fault"))
    assert topics.frames_built == 1
    assert arm.sent == [
        {
            "schema_version": COMPONENT_STATE_SCHEMA,
            "component_id": "arm",
            "state": {"component_id": "arm", "lifecycle": "fault"},
        }
    ]
    # Age fields alone are not a change.
    topics.update(_shell("fault", observed=99))
    assert topics.frames_built == 1
    topics.update(_shell("enabled", observed=99))
    assert [frame["state"]["lifecycle"] for frame in arm.sent] == ["fault", "enabled"]

    process = factory.live["/manyforge/processes/arm_driver/state"]
    process.subscribers = 1
    topics.update(_shell("enabled", observed=5))
    assert process.sent == [
        {
            "schema_version": "manyforge.medkit_process_state.v1",
            "runtime_unit_id": "arm_driver",
            "state": {"runtime_unit_id": "arm_driver", "converged": True},
        }
    ]


def test_applied_identity_needs_a_converged_manager():
    shell = _shell()
    assert applied_identity(shell) == ("cell-a", "graph.1", "bundle.1")
    shell["runtime"]["sections"]["manager"]["payload"]["manager_ready"] = False
    assert applied_identity(shell) is None


def test_merger_echoes_heartbeats_merges_deltas_and_credits():
    sent: list[dict] = []
    merger = ShellMerger(3, lambda text: sent.append(json.loads(text)))
    merger.receive(
        json.dumps({"message_kind": "heartbeat_challenge", "control_session_number": 3, "challenge_sequence": "9"})
    )
    assert sent == [
        {
            "message_kind": "heartbeat_echo",
            "control_session_number": 3,
            "client_sequence": "1",
            "challenge_sequence": "9",
        }
    ]
    merger.receive(
        json.dumps(
            {
                "message_kind": "snapshot",
                "control_session_number": 3,
                "state_sequence": "1",
                "shell": {"complete": True, "alarms": 1, "component_state": 2},
            }
        )
    )
    merger.receive(
        json.dumps(
            {
                "message_kind": "delta",
                "control_session_number": 3,
                "shell": {"complete": False, "authoring_workspace": 5},
            }
        )
    )
    shell, first, credit = merger.take()
    assert (first, credit) == (True, "1")
    assert shell == {"complete": True, "alarms": 1, "component_state": 2, "authoring_workspace": 5}
    merger.credit(credit)
    assert sent[-1] == {"message_kind": "state_applied", "control_session_number": 3, "state_sequence": "1"}
    merger.receive(
        json.dumps(
            {
                "message_kind": "delta",
                "control_session_number": 3,
                "state_sequence": "2",
                "shell": {"complete": False, "alarms": 7},
            }
        )
    )
    shell, first, credit = merger.take()
    assert (shell["alarms"], first, credit) == (7, False, "2")
    # The client never sends a command.
    assert {message["message_kind"] for message in sent} == {"heartbeat_echo", "state_applied"}


def test_control_url():
    assert control_url("http://127.0.0.1:9000") == "ws://127.0.0.1:9000/ws/control"
    assert control_url("https://cell.local/") == "wss://cell.local/ws/control"
