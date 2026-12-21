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
RUN = 7
PROGRAM = {"application_start_id": START, "program_run_id": RUN}


def counts(run: int, *, succeeded: int, failed: int = 0) -> dict:
    return {
        "schema_version": "manyforge.program_node_counts.v1",
        "program_run_id": run,
        "totals": {"succeeded": succeeded, "failed": failed},
    }


class FakeCell:
    def __init__(self) -> None:
        self.start = START
        self.rows: list[dict] = []
        self.calls: list[tuple[str, dict]] = []
        self.fault = ""
        self.pruned = set()
        self.append("application_started", {"application_start_id": START})
        for position in range(2, 36):
            self.append("program_node_attempt_finished", {
                "attempt": {"program_run_id": RUN, "node_attempt_id": position},
                "text": "recorded value",
            })
        self.rechain()

    def append(self, kind: str, payload: dict, *, start: str | None = None) -> None:
        sequence = len(self.rows) + 1
        self.rows.append({
            "sequence": sequence,
            "application_start_id": start or self.start,
            "wall_clock_regressed": False,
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

    def restart(self, shutdown: str | None = "clean") -> None:
        self.start = RESTART
        self.append("application_started", {"application_start_id": RESTART})
        session_id = "b" * 32
        report = {
            "schema_version": "manyforge.workbench_previous_session.v5",
            "application_start_id": START,
            "session_id": session_id,
            "archive_relative_path": "previous-runs/" + session_id,
            "shutdown": shutdown,
            "effects": "closed",
            "history_coverage": "not_imported",
            "message": "The previous run ended.",
            "journal_families": ["manager", "kernel_operation"],
            "unfinished_operations": [],
            "unfinished_operation_count": 0,
            "application_end": None,
            "archived_older_marker": None,
            "started_at_utc_ns": None,
            "reported_at_utc_ns": "1800000000000000000",
        }
        if shutdown is None:
            del report["shutdown"]
        self.append("previous_session_report", report, start=START)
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
    result = evaluate(cell.get, **PROGRAM)
    assert result["verdict"] == "PASS"
    assert result["program"] == PROGRAM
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
    result = evaluate(cell.get, **PROGRAM)
    assert result["verdict"] == "FAIL"
    assert result["checks"][check] == "FAIL"


def test_row_budget_keeps_incomplete_export_unjudged() -> None:
    cell = FakeCell()
    assert evaluate(cell.get, max_rows=10, **PROGRAM)["verdict"] == "UNJUDGED"


@pytest.mark.parametrize("rewrite", [False, True])
def test_restart_checks_old_records_even_when_both_exports_verify(rewrite: bool) -> None:
    cell = FakeCell()
    prior = evaluate(cell.get, **PROGRAM)
    assert prior["verdict"] == "PASS"
    cell.restart()
    if rewrite:
        cell.rows[16]["event"]["payload"]["text"] = "rewritten old record"
        cell.rechain()
    result = evaluate(cell.get, prior=prior)
    assert result["program"] == PROGRAM
    assert result["checks"]["chain"] == "PASS"
    assert result["checks"]["restart"] == "PASS"
    assert result["checks"]["retained_rows"] == ("FAIL" if rewrite else "PASS")
    assert result["verdict"] == ("FAIL" if rewrite else "PASS")


@pytest.mark.parametrize("before, after, verdict", [(False, True, "PASS"), (True, False, "FAIL")])
def test_restart_allows_a_late_regression_flag_but_never_its_clearing(
        before: bool, after: bool, verdict: str) -> None:
    # History may flag a retained row later, when a late predecessor proves
    # its wall time uncertain; it never clears a flag.
    cell = FakeCell()
    cell.rows[16]["wall_clock_regressed"] = before
    prior = evaluate(cell.get, **PROGRAM)
    assert prior["verdict"] == "PASS"
    assert prior["regressed"] == (["17"] if before else [])
    cell.restart()
    cell.rows[16]["wall_clock_regressed"] = after
    result = evaluate(cell.get, prior=prior)
    assert result["hashes"]["17"] == prior["hashes"]["17"]
    assert result["regressed"] == (["17"] if after else [])
    assert result["checks"]["restart"] == "PASS"
    assert result["checks"]["retained_rows"] == verdict
    assert result["verdict"] == verdict


def test_restart_refuses_a_prior_summary_without_its_regressed_rows() -> None:
    # An older summary hashed the flag with the row and listed no flagged
    # rows, so its hashes cannot be compared.
    cell = FakeCell()
    prior = evaluate(cell.get, **PROGRAM)
    assert prior["verdict"] == "PASS"
    del prior["regressed"]
    cell.restart()
    result = evaluate(cell.get, prior=prior)
    assert result["checks"]["prior_regressed"] == "FAIL"
    assert result["verdict"] == "FAIL"


@pytest.mark.parametrize("shutdown, verdict", [("unknown", "UNJUDGED"), (None, "UNJUDGED"), ("crashed", "FAIL")])
def test_restart_needs_a_clean_previous_shutdown(shutdown: str | None, verdict: str) -> None:
    cell = FakeCell()
    prior = evaluate(cell.get, **PROGRAM)
    cell.restart(shutdown)
    result = evaluate(cell.get, prior=prior)
    assert result["checks"]["restart"] == verdict
    assert result["verdict"] == verdict


def test_restart_accepts_only_accounted_holes() -> None:
    cell = FakeCell()
    prior = evaluate(cell.get, **PROGRAM)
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


@pytest.mark.parametrize("start, run", [(START, RUN + 1), (RESTART, RUN)])
def test_program_evidence_must_match_both_identities(start: str, run: int) -> None:
    cell = FakeCell()
    cell.append("program_node_counts", counts(RUN, succeeded=3))
    cell.rechain()
    result = evaluate(cell.get, application_start_id=start, program_run_id=run)
    assert result["checks"]["program_evidence"] == "UNJUDGED"
    assert result["attempts"] == result["count_rows"] == 0


def test_counts_prove_progress_until_pruning_leaves_only_counts() -> None:
    cell = FakeCell()
    for row in cell.rows[1:]:
        row["event"]["event_type"] = "clock_anchor"
    cell.append("program_node_counts", counts(RUN, succeeded=0))
    cell.append("program_node_counts", counts(RUN, succeeded=0, failed=2))
    cell.rechain()
    prior = evaluate(cell.get, **PROGRAM)
    assert prior["verdict"] == "PASS"
    assert prior["attempts"] == 0
    assert prior["count_rows"] == 1

    cell.restart()
    cell.pruned = {2}
    result = evaluate(cell.get, prior=prior)
    assert result["checks"]["program_evidence"] == "UNJUDGED"
    assert result["checks"]["retention"] == "PASS"
    assert result["verdict"] == "UNJUDGED"


def test_export_counts_nested_and_flat_loss_markers() -> None:
    cell = FakeCell()
    cell.append("historian_records_lost", {"lost_count": 3})
    cell.append("historian_records_lost", {"kind": "records_lost", "records_lost": {"lost_count": 5}})
    cell.rechain()
    result = evaluate(cell.get, **PROGRAM)
    assert result["verdict"] == "PASS"
    assert result["lost_records"] == 8
