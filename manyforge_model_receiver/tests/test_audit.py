"""The model-attempt audit commit on M5 (OD-425 (4); S1.10b's command)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from manyforge_model_receiver.audit import (
    ManagerModelAttemptAuditSink,
    ModelAttemptAuditCommitError,
)


_RECORD = {"model_attempt_id": "k" * 32, "schema_version": "manyforge.program_model_attempt.v3"}


def _sink(reply: dict) -> tuple[ManagerModelAttemptAuditSink, list]:
    calls: list = []

    def commit(root: str, record: str) -> str:
        calls.append((root, json.loads(record)))
        return json.dumps(reply)

    return ManagerModelAttemptAuditSink(Path("/run/manager"), commit=commit), calls


@pytest.mark.parametrize("status", ["stored", "duplicate"])
def test_a_stored_or_duplicate_receipt_lets_the_node_advance(status: str) -> None:
    sink, calls = _sink(
        {
            "ok": True,
            "value": {
                "event_id": "event-1",
                "record_id": _RECORD["model_attempt_id"],
                "schema_version": "manyforge.program_model_receiver_commit.v1",
                "status": status,
            },
        }
    )
    sink.commit(_RECORD)
    assert calls == [("/run/manager", _RECORD)]


def test_a_refusal_keeps_the_managers_code_and_raises() -> None:
    sink, _calls = _sink({"ok": False, "error": {"code": "historian_storage_full", "details": {}, "producer": "event_historian"}})
    with pytest.raises(ModelAttemptAuditCommitError, match="historian_storage_full"):
        sink.commit(_RECORD)


def test_a_receipt_for_another_attempt_is_refused() -> None:
    sink, _calls = _sink(
        {
            "ok": True,
            "value": {
                "event_id": "event-1",
                "record_id": "other",
                "schema_version": "manyforge.program_model_receiver_commit.v1",
                "status": "stored",
            },
        }
    )
    with pytest.raises(ModelAttemptAuditCommitError, match="invalid"):
        sink.commit(_RECORD)


def test_the_record_is_written_as_rfc8785_canonical_json() -> None:
    """I-266: an integral float such as ``latency_ms: 0.0`` is written ``0``,
    the canonical spelling the Manager's History requires."""
    texts: list[str] = []

    def commit(root: str, record: str) -> str:
        texts.append(record)
        return json.dumps(
            {
                "ok": True,
                "value": {
                    "event_id": "event-1",
                    "record_id": _RECORD["model_attempt_id"],
                    "schema_version": "manyforge.program_model_receiver_commit.v1",
                    "status": "stored",
                },
            }
        )

    sink = ManagerModelAttemptAuditSink(Path("/run/manager"), commit=commit)
    sink.commit({**_RECORD, "latency_ms": 0.0, "usage": {"cost": 1.5, "tokens": 30000.0}})
    assert texts == [
        '{"latency_ms":0,"model_attempt_id":"' + _RECORD["model_attempt_id"] + '",'
        '"schema_version":"manyforge.program_model_attempt.v3",'
        '"usage":{"cost":1.5,"tokens":30000}}'
    ]


def test_a_build_summary_is_named_by_its_selection_build_id() -> None:
    record = {
        "schema_version": "manyforge.program_scene_selection_build.v1",
        "selection_build_id": "b" * 32,
    }
    sink, calls = _sink(
        {
            "ok": True,
            "value": {
                "event_id": "event-1",
                "record_id": record["selection_build_id"],
                "schema_version": "manyforge.program_model_receiver_commit.v1",
                "status": "stored",
            },
        }
    )
    assert sink.commit(record) == "event-1"
    assert calls == [("/run/manager", record)]


def test_a_record_of_another_schema_is_not_sent() -> None:
    sink, calls = _sink({"ok": True, "value": {}})
    with pytest.raises(ModelAttemptAuditCommitError, match="not supported"):
        sink.commit({**_RECORD, "schema_version": "manyforge.program_model_attempt.v2"})
    assert calls == []
