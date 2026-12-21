"""Exercise the History export gate against a paged fake cell."""

from __future__ import annotations

from copy import deepcopy
import json

import pytest

from manyforge_headless_api.history_export import CHAIN_START, chain_digest, persistence_digest
from manyforge_headless_api.history_time import published_history_detail, published_history_page
from scripts.soak.history_export_gate.gate import evaluate

HISTORY = "/api/execution/history"
EXPORT = f"{HISTORY}/export"
START = "1234567890123456"
RESTART = "2345678901234567"


class FakeCell:
    def __init__(self) -> None:
        self.start = START
        self.rows: list[dict] = []
        self.calls: list[tuple[str, dict]] = []
        self.fault = ""
        self.pruned = set()
        self.append("application_started", {"application_start_id": START})
        for position in range(2, 36):
            self.append("program_node_attempt_finished", {"position": position, "text": "recorded value"})
        self.rechain()

    def append(self, kind: str, payload: dict, *, start: str | None = None) -> None:
        sequence = len(self.rows) + 1
        self.rows.append({
            "sequence": sequence,
            "application_start_id": start or self.start,
            "event": {
                "schema_version": "manyforge.historian_event.v3",
                "event_id": f"event-{sequence:032x}",
                "event_type": kind,
                "component": "manyforge.headless",
                "severity": "INFO",
                "occurred_at_ns": sequence,
                "occurred_at_utc_ns": str(1_800_000_000_000_000_000 + sequence),
                "payload": payload,
            },
        })

    def rechain(self) -> None:
        previous = CHAIN_START
        for row in self.rows:
            event = row["event"]
            payload = json.dumps(event["payload"], sort_keys=True, separators=(",", ":"), ensure_ascii=False)
            digest = persistence_digest(
                event["component"], event["event_id"], event["event_type"],
                event["occurred_at_ns"], int(event["occurred_at_utc_ns"]), payload, event["severity"],
            )
            link = chain_digest(previous, row["sequence"], row["application_start_id"], digest)
            row.update(persistence_digest=digest, chain_previous=previous, chain_digest=link)
            previous = link

    def restart(self) -> None:
        self.start = RESTART
        self.append("application_started", {"application_start_id": RESTART})
        self.append("previous_session_report", {
            "schema_version": "manyforge.workbench_previous_session.v2",
            "application_start_id": START,
            "session_id": "b" * 32,
            "unfinished_operations": [],
        }, start=START)
        self.rechain()

    def get(self, path: str, params: dict) -> dict:
        self.calls.append((path, dict(params)))
        if path not in (HISTORY, EXPORT):
            assert path.startswith(f"{HISTORY}/")
            sequence = int(path.rsplit("/", 1)[1])
            row = deepcopy(self.rows[sequence - 1])
            if self.fault == "detail":
                row["event"]["payload"]["text"] = "different detail"
            return published_history_detail({
                "schema_version": "manyforge.historian_detail.v3",
                "sequence": sequence,
                "event": row["event"],
                "sections": {},
            })

        before = params.get("before_sequence")
        after = params.get("after_sequence")
        limit = int(params.get("limit", 32))
        assert 1 <= limit <= 32
        kinds = params.get("event_types")
        if isinstance(kinds, str):
            kinds = [kinds]
        rows = [row for row in self.rows
                if row["sequence"] not in self.pruned and (before is None or row["sequence"] < int(before))
                and (after is None or row["sequence"] > int(after))
                and (not kinds or row["event"]["event_type"] in kinds)]
        if after is None:
            rows.reverse()
        truncated = len(rows) > limit
        selected = deepcopy(rows[:limit])
        cursor = selected[-1]["sequence"] if truncated else None

        if path == EXPORT and before is None:
            if self.fault == "chain":
                selected[0]["chain_digest"] = CHAIN_START
            if self.fault == "cursor":
                cursor = 0
            # The first page is captured before its own audit record is written.
            self.append("history_exported", {
                "schema_version": "manyforge.history_exported.v1",
                "filters": {},
            })
            self.rechain()
        if path == HISTORY:
            selected = [{
                "sequence": row["sequence"],
                "application_start_id": row["application_start_id"],
                "event": {name: row["event"][name] for name in
                          ("event_id", "event_type", "component", "severity", "occurred_at_ns", "occurred_at_utc_ns")},
            } for row in selected]
        return published_history_page({
            "schema_version": ("manyforge.historian_export_page.v1" if path == EXPORT
                               else "manyforge.historian_summary_page.v3"),
            "events": selected,
            "truncated": truncated,
            "next_before_sequence": cursor if after is None else None,
            "next_after_sequence": cursor if after is not None else None,
            "oldest_kept_sequence": 1,
            "gap": None,
            "retention": {"prior_pruning_known": True, "partitions": [{"pruned_count": str(len(self.pruned))}]},
        })


def test_complete_export_matches_summary_detail_chain_and_audit() -> None:
    cell = FakeCell()
    assert evaluate(cell.get)["verdict"] == "PASS"
    assert cell.calls[0][0] == HISTORY
    assert [params.get("before_sequence") for path, params in cell.calls if path == EXPORT] == [None, 4]
    assert any(path == HISTORY and params.get("after_sequence") == 35
               and params.get("event_types") in ("history_exported", ["history_exported"], ("history_exported",))
               for path, params in cell.calls)


@pytest.mark.parametrize("fault, check", [
    ("chain", "chain"),
    ("detail", "published_events"),
    ("cursor", "continuation"),
])
def test_export_verification_fails_on_inconsistent_evidence(fault: str, check: str) -> None:
    cell = FakeCell()
    cell.fault = fault
    result = evaluate(cell.get)
    assert result["verdict"] == "FAIL"
    assert result["checks"][check] == "FAIL"


def test_row_budget_keeps_incomplete_export_unjudged() -> None:
    cell = FakeCell()
    assert evaluate(cell.get, max_rows=10)["verdict"] == "UNJUDGED"


@pytest.mark.parametrize("rewrite", [False, True])
def test_restart_checks_old_records_even_when_both_exports_verify(rewrite: bool) -> None:
    cell = FakeCell()
    prior = evaluate(cell.get)
    assert prior["verdict"] == "PASS"
    cell.restart()
    if rewrite:
        cell.rows[16]["event"]["payload"]["text"] = "rewritten old record"
        cell.rechain()
    result = evaluate(cell.get, prior=prior)
    assert result["checks"]["chain"] == "PASS"
    assert result["checks"]["restart"] == "PASS"
    assert result["checks"]["retained_rows"] == ("FAIL" if rewrite else "PASS")
    assert result["verdict"] == ("FAIL" if rewrite else "PASS")


def test_restart_accepts_only_accounted_holes() -> None:
    cell = FakeCell()
    prior = evaluate(cell.get)
    cell.restart()
    cell.pruned = {5, 6}
    result = evaluate(cell.get, prior=prior)
    assert result["verdict"] == "PASS"
    assert result["removed"] == result["holes"] == 2

    def missing_evidence(path, params):
        page = cell.get(path, params)
        if path == EXPORT:
            page["retention"]["partitions"][0]["pruned_count"] = "1"
        return page

    assert evaluate(missing_evidence, prior=prior)["verdict"] == "FAIL"
