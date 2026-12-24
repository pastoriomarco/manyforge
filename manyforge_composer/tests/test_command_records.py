"""Composer's own commands and refused requests reach History, once each and
never at the command's cost."""

from __future__ import annotations

import threading
from typing import Any

from fastapi import HTTPException
import pytest

from manyforge_composer.backend.apply_orchestration import (
    ApplyCommands,
    apply_recorded_by_manager,
)
from manyforge_composer.backend.command_records import MAXIMUM_WAITING, CommandRecords
from manyforge_headless_api.client import HeadlessClientError

KEY = "a" * 32


class _Client:
    def __init__(self) -> None:
        self.outcomes: list[dict[str, Any]] = []
        self.windows: list[dict[str, Any]] = []
        self.fail_after: int | None = None
        self.refused_source: str | None = None
        self.gate = threading.Event()
        self.gate.set()

    def record_command_outcome(self, body: dict[str, Any]) -> dict[str, Any]:
        self.gate.wait()
        self.outcomes.append(body)
        return {"recorded": True}

    def record_request_rejections(self, **window: Any) -> dict[str, Any]:
        if window["source"] == self.refused_source:
            raise HeadlessClientError("invalid_request", "", 422)
        if len(self.windows) == self.fail_after:
            raise ConnectionError
        self.windows.append(window)
        return {"recorded": True}


def _windows(count: int) -> list[dict[str, Any]]:
    return [{"source": f"10.0.{n // 250}.{n % 250}", "window_start_ns": 1, "window_end_ns": 2,
             "count": 1, "first_rejection": {"code": "x"}} for n in range(count)]


def test_a_window_of_more_clients_than_the_queue_holds_is_sent_whole() -> None:
    client = _Client()
    records = CommandRecords(client)
    records.request_rejections(_windows(MAXIMUM_WAITING * 3))
    records.close()
    assert client.windows == _windows(MAXIMUM_WAITING * 3)


def test_a_refused_record_does_not_cost_the_ones_after_it(caplog) -> None:
    client, windows = _Client(), _windows(4)
    client.refused_source = windows[1]["source"]
    records = CommandRecords(client)
    records.request_rejections(windows)
    records.close()
    assert client.windows == [windows[0], *windows[2:]]
    [line] = [entry for entry in caplog.records if entry.message == "history_records_not_sent"]
    assert line.lost == 1


def test_the_windows_that_were_not_sent_are_counted(caplog) -> None:
    client = _Client()
    client.fail_after = 2
    records = CommandRecords(client)
    records.request_rejections(_windows(5))
    records.close()
    assert len(client.windows) == 2
    [line] = [entry for entry in caplog.records if entry.message == "history_records_not_sent"]
    assert line.lost == 3


def _recorded(run: Any) -> list[dict[str, Any]]:
    client = _Client()
    records = CommandRecords(client)
    commands = ApplyCommands(records)
    try:
        commands.run("scenario_load", KEY, run, lambda: {"scenario_id": "cell-pick"})
    except HTTPException:
        pass
    commands.ended_row(KEY)
    records.close()
    return client.outcomes


def test_a_refused_load_is_one_record_with_its_error_and_scenario() -> None:
    def run() -> Any:
        raise HTTPException(422, {"code": "scenario_document_invalid", "producer": "composer",
                                  "message": "line 3", "details": {"line": 3}})

    [body] = _recorded(run)
    assert (body["command"], body["outcome"]) == ("scenario_load", "refused")
    assert body["error"]["code"] == "scenario_document_invalid"
    assert body["facts"]["scenario_id"] == "cell-pick"


def test_what_the_manager_recorded_a_question_and_a_success_are_not_recorded() -> None:
    def recorded_by_manager() -> Any:
        apply_recorded_by_manager()
        raise HTTPException(409, {"code": "apply_failed"})

    def question() -> Any:
        raise HTTPException(409, {"code": "scenario_discard_confirmation_required"})

    for run in (recorded_by_manager, question,
                lambda: {"outcome": "succeeded", "components": []}):
        assert _recorded(run) == []


def test_a_save_is_recorded_with_its_end() -> None:
    client = _Client()
    records = CommandRecords(client)
    with records.recording("scenario_save", path="/cell/pick"):
        pass
    with pytest.raises(PermissionError), records.recording("scenario_save", path="/cell/pick"):
        raise PermissionError("https://operator:secret@store/")
    records.close()
    saved, failed = client.outcomes
    assert (saved["outcome"], saved["error"], saved["facts"]) == (
        "succeeded", None, {"path": "/cell/pick"})
    assert failed["outcome"] == "failed"
    # The type only: the exception's text may hold what the request carried.
    assert failed["error"] == {
        "producer": "composer", "code": "composer_internal_failure",
        "external_text": {"text": "PermissionError", "cut": False}}


def test_a_record_keeps_only_names_numbers_and_identifiers_of_the_details() -> None:
    client = _Client()
    records = CommandRecords(client)
    records.command("scenario_load", "refused", {"code": "scenario_document_invalid", "details": {
        "line": 3, "problem": {"path": "program.nodes", "text": "got 'my password'"},
        "source": "https://operator:secret@store/a", "Odd Key": 1}})
    records.command("scenario_load", "refused", {"code": "x", "details": {"text": "free text"}})
    records.close()
    first, second = client.outcomes
    assert first["error"]["details"] == {"line": 3, "problem": {"path": "program.nodes"}}
    assert "details" not in second["error"]


def test_a_stalled_history_never_delays_a_command_and_the_wait_is_bounded() -> None:
    client = _Client()
    client.gate.clear()
    records = CommandRecords(client)
    for _ in range(MAXIMUM_WAITING + 20):
        records.command("scenario_save", "succeeded")
    client.gate.set()
    records.close()
    assert len(client.outcomes) == MAXIMUM_WAITING
