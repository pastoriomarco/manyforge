"""The component-frame check reads the Manager's run-start read reply (OD-467 (v)).

The stand-in answers with the bytes the Manager sends: ``RunStartReadResponse``
(manager_daemon.cpp) around ``AppliedProgramProjection::ComponentFrameLookup``'s
result (applied_program_projection.cpp), or ``ErrorResponse`` on a refusal.
"""

from __future__ import annotations

import json
from typing import Any

import pytest

from manyforge_behavior.assistant_program_port import ProgramAssistantPortError
from manyforge_behavior.model_output import ModelOutputValidationError
from manyforge_model_receiver.scene import ManagerProgramSceneSource
from manyforge_model_receiver.service import CapturedDeployment


_BUNDLE = "sha256:" + "c" * 64
_GRAPH = "sha256:" + "d" * 64
_FRAME = {"component_id": "tool", "frame_id": "TCP"}


def _wire(value: dict[str, Any]) -> dict[str, Any]:
    """The Manager's canonical JSON bytes, as the gateway binding decodes them."""
    data = json.dumps(value, separators=(",", ":"), sort_keys=True).encode("utf-8")
    return json.loads(data)


class _Manager:
    """``component_frame_lookup`` as the Manager answers it."""

    def __init__(self, *, frames: set[tuple[str, str]], answer_graph: str = _GRAPH) -> None:
        self.frames = frames
        self.answer_graph = answer_graph
        self.calls: list[tuple[str, dict[str, Any]]] = []

    def manager(self, command: str, members: dict[str, Any] | None = None) -> dict[str, Any]:
        self.calls.append((command, dict(members or {})))
        assert command == "component_frame_lookup"
        frame = members["frame"]
        if (frame["component_id"], frame["frame_id"]) not in self.frames:
            return _wire(
                {
                    "api_version": "manyforge.manager_command_response.v3",
                    "error": {
                        "code": "frame_missing",
                        "details": {},
                        "message": "component frame is absent from the retained model",
                        "producer": "component_manager",
                    },
                    "ok": False,
                }
            )
        return _wire(
            {
                "api_version": "manyforge.manager_command_response.v3",
                "ok": True,
                "read": "component_frame_lookup",
                "value": {
                    "schema_version": "manyforge.component_frame_lookup_result.v1",
                    "retained_bundle_id": members["retained_bundle_id"],
                    "graph_revision": self.answer_graph,
                    "frame": frame,
                    "exists": True,
                },
            }
        )


def test_existing_frame_is_accepted_through_the_manager_reply() -> None:
    manager = _Manager(frames={("tool", "TCP")})
    ManagerProgramSceneSource(manager).validate_component_frame(
        CapturedDeployment(_BUNDLE, _GRAPH), _FRAME
    )
    assert manager.calls == [
        (
            "component_frame_lookup",
            {
                "schema_version": "manyforge.component_frame_lookup.v1",
                "retained_bundle_id": _BUNDLE,
                "graph_revision": _GRAPH,
                "frame": _FRAME,
            },
        )
    ]


def test_missing_frame_stays_the_output_schema_error() -> None:
    source = ManagerProgramSceneSource(_Manager(frames=set()))
    with pytest.raises(ModelOutputValidationError, match="component frame is absent"):
        source.validate_component_frame(CapturedDeployment(_BUNDLE, _GRAPH), _FRAME)


def test_answer_of_another_identity_stays_refused() -> None:
    source = ManagerProgramSceneSource(
        _Manager(frames={("tool", "TCP")}, answer_graph="sha256:" + "e" * 64)
    )
    with pytest.raises(RuntimeError, match="crossed its captured identity"):
        source.validate_component_frame(CapturedDeployment(_BUNDLE, _GRAPH), _FRAME)


@pytest.mark.parametrize(
    "reply",
    [
        {"api_version": "manyforge.manager_command_response.v3", "ok": True},
        {"ok": True, "read": "applied_program", "value": {}},
        {"ok": True, "read": "component_frame_lookup", "value": None},
    ],
)
def test_malformed_envelope_is_refused(reply: dict[str, Any]) -> None:
    class _Malformed:
        def manager(self, command: str, members: dict[str, Any] | None = None) -> dict[str, Any]:
            return reply

    source = ManagerProgramSceneSource(_Malformed())
    with pytest.raises(ProgramAssistantPortError, match="manager_command_response_invalid"):
        source.validate_component_frame(CapturedDeployment(_BUNDLE, _GRAPH), _FRAME)
