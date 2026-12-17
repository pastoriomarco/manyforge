"""The Python link stand-ins (tests/contract/standins/link_view_standin.py;
C13, OD-470 (ab)): one per interface root with a Python view, each sending
and accepting only what the generated bindings allow."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest
from pydantic import ValidationError

sys.path.insert(0, str(Path(__file__).resolve().parent / "standins"))

import generate_standins  # noqa: E402
import link_view_standin as standins  # noqa: E402
from fbs_model import load  # noqa: E402
from generate_link_schema import SCHEMA_DIR  # noqa: E402

COMMAND = {"api_version": "manyforge.execution_command.v5", "command": "cell_admission_get", "schema_version": 1}
# A LinkError (C19): typed code, its details arm (none for this code), no text.
REFUSAL = {"api_version": "manyforge.execution_command_response.v8", "schema_version": 1, "ok": False,
           "error": {"code": "program_run_cleanup_failed", "details": {}, "producer": "kernel"}}


def test_every_link_root_but_the_engine_frames_has_a_view_standin() -> None:
    roots = set(generate_standins.interfaces(load(sorted(SCHEMA_DIR.glob("*.fbs")))))
    assert {"P1Request", "P2Frame", "P3Frame", "P4Frame", "ManagerCommandRequest", "ManagerStatusFrame",
            "ExecutionEventFrame", "HostLivenessFrame", "HostManagementFrame", "ViewerPoseFrame"} <= roots
    assert set(standins.ROOTS) == roots - standins.ENGINE_FRAMES
    for request, reply in standins.ONE_SHOT.values():
        assert request in standins.ROOTS and reply in standins.ROOTS


def test_a_standin_sends_what_the_schema_allows_in_canonical_form() -> None:
    assert standins.ViewStandIn("ExecutionCommand").send(COMMAND) == COMMAND
    assert standins.ViewStandIn("ExecutionReply").send(REFUSAL) == REFUSAL
    assert standins.ViewStandIn("ExecutionCommand").received(COMMAND).command == "cell_admission_get"


@pytest.mark.parametrize("root", sorted(standins.ROOTS))
def test_a_member_the_schema_does_not_have_is_refused(root: str) -> None:
    standin = standins.ViewStandIn(root)
    with pytest.raises(ValidationError):
        standin.send({"unknown_member": 1})
    with pytest.raises(ValidationError):
        standin.received({"unknown_member": 1})


def test_a_reply_of_another_api_version_is_refused() -> None:
    with pytest.raises(ValidationError):
        standins.ViewStandIn("ExecutionReply").received({**REFUSAL, "api_version": "manyforge.other.v1"})
