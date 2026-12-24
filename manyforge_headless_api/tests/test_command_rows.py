"""The command-row table of commands answered at acceptance (OD-214)."""

from __future__ import annotations

import itertools

import pytest

from manyforge_headless_api.command_rows import CommandRowTable
from manyforge_headless_api.program_cycle import (
    MAXIMUM_ENDED_COMMAND_ROWS,
    RunnerCommandsDTO,
)


def _error(code: str, details: dict | None = None) -> dict:
    return {"code": code, "details": details or {}, "producer": "headless_api"}


def _table() -> tuple[CommandRowTable, list[None]]:
    changes: list[None] = []
    clock = itertools.count(1_763_112_345_678_901_234)
    table = CommandRowTable(on_change=lambda: changes.append(None), clock_ns=lambda: next(clock))
    return table, changes


def test_a_row_is_accepted_steps_and_ends_in_the_runner_row_shape() -> None:
    table, changes = _table()
    key = "a" * 32

    accepted = table.accept("start", key, step="admitting")
    table.step(key, "claiming")
    ended = table.end(key, "failed", _error("program_run_started_then_failed", {"program_run_id": 3}))

    assert accepted == {
        "kind": "start", "request_key": key, "step": "admitting",
        "accepted_at_ns": "1763112345678901234", "end": None,
    }
    assert ended == {
        "kind": "start", "request_key": key, "step": "claiming",
        "accepted_at_ns": "1763112345678901234",
        "end": {"outcome": "failed",
                "error": _error("program_run_started_then_failed", {"program_run_id": 3}),
                "finished_at_ns": "1763112345678901235"},
    }
    snapshot = table.snapshot()
    assert snapshot == {"in_progress": None, "ended": [ended]}
    # The same shape the runner publishes, validated by its DTO.
    RunnerCommandsDTO.model_validate(snapshot)
    # Every acceptance, step and end wakes the observer once.
    assert len(changes) == 3


def test_a_refusal_before_acceptance_is_an_ended_row_never_accepted() -> None:
    table, _changes = _table()
    row = table.refuse("start", "b" * 32, _error("apply_in_progress"), step_source=None)
    assert row["accepted_at_ns"] is None and row["step"] is None
    assert row["end"]["outcome"] == "refused" and row["end"]["error"] == _error("apply_in_progress")
    assert row["step_source"] is None
    assert table.find("b" * 32) == row


def test_a_kept_key_is_found_as_it_now_stands() -> None:
    table, _changes = _table()
    table.accept("start", "c" * 32, step="admitting", captured_input_digest="d")
    table.update("c" * 32, captured_input_digest="e")
    assert table.find("c" * 32)["captured_input_digest"] == "e"
    assert table.find("d" * 32) is None
    # A copy: the caller cannot change the kept row.
    table.find("c" * 32)["step"] = "x"
    assert table.find("c" * 32)["step"] == "admitting"


def test_one_command_at_a_time_and_only_the_last_ended_rows_are_kept() -> None:
    table, _changes = _table()
    table.accept("start", "0" * 32)
    with pytest.raises(RuntimeError):
        table.accept("start", "1" * 32)
    table.end("0" * 32, "succeeded")
    for index in range(1, MAXIMUM_ENDED_COMMAND_ROWS + 2):
        key = f"{index:032x}"
        table.accept("start", key)
        table.end(key, "succeeded")
    ended = table.snapshot()["ended"]
    assert len(ended) == MAXIMUM_ENDED_COMMAND_ROWS
    # Newest first; the oldest are forgotten.
    assert ended[0]["request_key"] == f"{MAXIMUM_ENDED_COMMAND_ROWS + 1:032x}"
    assert table.find("0" * 32) is None


def test_an_end_has_a_typed_error_exactly_when_it_did_not_succeed() -> None:
    table, _changes = _table()
    table.accept("start", "e" * 32)
    with pytest.raises(ValueError):
        table.end("e" * 32, "succeeded", _error("x"))
    with pytest.raises(ValueError):
        table.end("e" * 32, "failed")
    # The error is whole (code, details, producer) and carries no text.
    with pytest.raises(ValueError):
        table.end("e" * 32, "failed", {"code": "x"})
    with pytest.raises(ValueError):
        table.end("e" * 32, "failed", {**_error("x"), "message": "text"})
    # An Apply-level row keeps its component rows as a row member, beside the end.
    ended = table.end("e" * 32, "succeeded", None, components=[])
    assert ended["components"] == [] and ended["end"]["error"] is None


def test_the_end_keeps_the_whole_typed_error_with_its_cause() -> None:
    table, _changes = _table()
    table.accept("scenario_load", "9" * 32, components=None)
    error = {
        "code": "activation_preparation_failed", "details": {"preparer_detail": "x"},
        "producer": "headless_api", "reason": "invalid_request",
        "cause": {"code": "invalid_request", "details": {"path": "/a"}, "producer": "deployment"},
    }
    ended = table.end("9" * 32, "failed", error, components=[{"component_id": "arm"}])
    assert ended["end"]["error"] == error
    assert ended["components"] == [{"component_id": "arm"}]
    # A copy: the caller cannot change the kept row.
    ended["end"]["error"]["cause"]["code"] = "x"
    assert table.find("9" * 32)["end"]["error"]["cause"]["code"] == "invalid_request"


def test_an_untyped_failure_before_acceptance_ends_unknown() -> None:
    table, _changes = _table()
    row = table.refuse(
        "scenario_load", "f" * 32,
        _error("program_runtime_control_outcome_unknown",
               {"command_kind": "scenario_load", "cause_code": "KeyError"}),
        outcome="unknown",
    )
    assert (row["accepted_at_ns"], row["step"]) == (None, None)
    assert row["end"]["outcome"] == "unknown"


def test_link_error_json_keeps_the_whole_chain_and_the_reference() -> None:
    from manyforge_headless_api.error_render import link_error_json
    from manyforge_headless_api.native import HeadlessApiError
    from manyforge_headless_api.program_cycle import is_typed_error

    deepest = {"code": "c", "details": {}, "producer": "p3"}
    error = HeadlessApiError(
        "a", details={"x": 1}, reference={"writer_epoch": 1, "sequence": 2},
        cause={"code": "b", "details": {}, "producer": "p2", "cause": deepest},
    )
    body = link_error_json(error)
    assert body == {
        "code": "a", "details": {"x": 1}, "producer": "headless_api",
        "reference": {"writer_epoch": 1, "sequence": 2},
        "cause": {"code": "b", "details": {}, "producer": "p2", "cause": deepest},
    }
    assert is_typed_error(body)
    table, _changes = _table()
    table.accept("start", "7" * 32)
    assert table.end("7" * 32, "failed", body)["end"]["error"] == body
