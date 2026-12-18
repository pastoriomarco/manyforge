# SPDX-License-Identifier: Apache-2.0
"""The read-only control-stream client that follows a linked run."""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from manyforge_handeye.run_observer import PROTOCOL, ControlStreamReader, run_facts

CONTROL_PROTOCOL = (Path(__file__).resolve().parents[2] / "manyforge_headless_api" / "control_protocol.py")


def run_shell(run_id: int, statuses: dict[str, str], end: str | None = None) -> dict:
    run = {"capture": {"program_run_id": run_id}, "node_statuses": statuses,
           "run_end": None if end is None else {"end_reason": end, "details": {}}}
    return {"program_cycle": {"run": run}}


def test_protocol_version_is_the_servers():
    version = re.search(r'^CONTROL_PROTOCOL_VERSION = "([^"]+)"', CONTROL_PROTOCOL.read_text(), re.M)
    assert version is not None and version.group(1) == PROTOCOL


def test_run_facts_only_for_the_linked_run():
    assert run_facts(run_shell(4, {"handeye_still_02": "running"}), 4) == ({"handeye_still_02": "running"}, None)
    assert run_facts(run_shell(4, {}, "completed"), 4) == ({}, "completed")
    assert run_facts(run_shell(5, {}), 4) is None
    assert run_facts({"program_cycle": {"run": None}}, 4) is None


def test_reader_answers_heartbeats_credits_states_and_reports_the_run():
    r = ControlStreamReader(4)
    hello = r.hello()
    assert hello["message_kind"] == "client_hello" and hello["supported_versions"] == [PROTOCOL]
    assert r.receive({"schema_version": PROTOCOL, "message_kind": "server_hello",
                      "control_session_number": 9}) == ([], None)
    replies, facts = r.receive({"message_kind": "heartbeat_challenge",
                                "control_session_number": 9, "challenge_sequence": "1"})
    assert facts is None and replies[0]["message_kind"] == "heartbeat_echo"
    assert replies[0]["challenge_sequence"] == "1" and replies[0]["client_sequence"] == "1"
    replies, facts = r.receive({"message_kind": "snapshot",
                                "control_session_number": 9, "state_sequence": "7",
                                "shell": {"complete": True, **run_shell(4, {})}})
    assert replies == [{"message_kind": "state_applied",
                        "control_session_number": 9, "state_sequence": "7"}]
    assert facts == ({}, None)
    _replies, facts = r.receive({"message_kind": "delta",
                                 "control_session_number": 9, "state_sequence": "8",
                                 "event_class": "node_progress",
                                 "shell": {"complete": False, **run_shell(4, {"handeye_still_03": "running"})}})
    assert facts == ({"handeye_still_03": "running"}, None)


def test_reader_refuses_another_session_or_protocol():
    r = ControlStreamReader(4)
    with pytest.raises(ValueError, match="control_protocol_mismatch"):
        r.receive({"schema_version": "other", "message_kind": "server_hello", "control_session_number": 9})
    r.receive({"schema_version": PROTOCOL, "message_kind": "server_hello", "control_session_number": 9})
    with pytest.raises(ValueError, match="control_session_mismatch"):
        r.receive({"message_kind": "heartbeat_challenge",
                   "control_session_number": 10, "challenge_sequence": "1"})
    with pytest.raises(ValueError, match="control_stream_closed"):
        r.receive({"message_kind": "error", "error": {"code": "control_session_closed"}})
