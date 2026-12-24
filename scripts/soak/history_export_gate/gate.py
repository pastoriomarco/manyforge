"""Verify one quiet History export against the running cell's public read routes."""
from __future__ import annotations

import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import sys
from urllib.error import HTTPError
from urllib.parse import urlencode
from urllib.request import urlopen

sys.path.insert(0, str(Path(__file__).resolve().parents[3]))
from manyforge_headless_api import history_export as export  # noqa: E402

HISTORY = "/api/execution/history"


class InvalidEvidence(ValueError):
    """The named check could not consume the public contract."""


def encoded(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":")).encode()


def rows(get, path, first, max_rows):
    page, before = first, None
    for _ in range(max_rows + 1):
        batch = page["events"]
        if len(batch) > 32:
            raise InvalidEvidence("page_limit")
        for row in batch:
            sequence = row["sequence"]
            if type(sequence) is not int or sequence <= 0 or (before is not None and sequence >= before):
                raise InvalidEvidence("sequence_order")
            before = sequence
            yield row
        cursor = page["next_before_sequence"]
        if page["truncated"] is False and cursor is None:
            return
        if page["truncated"] is not True or not batch or cursor != before:
            raise InvalidEvidence("continuation")
        page = get(path, {"limit": 32, "before_sequence": cursor})
    raise InvalidEvidence("page_limit")


def cuts(pair):
    """Exercise the shipped JSONL writer with two real records and no retained payload file."""
    for limits, marker, expected in (
        ({"max_rows": 2}, None, pair[::-1]),
        ({"max_rows": 1}, "max_rows", pair[:1]),
        ({"max_rows": 2, "max_bytes": len(encoded(pair[0])) + 1}, "max_bytes", pair[:1]),
    ):
        out = io.BytesIO()
        chain = export.ChainCheck()
        args = argparse.Namespace(signal_recording_id=None, capture_id=None)
        export.write_oldest_first(
            iter(pair), out, observe=chain.observe, **limits,
            header=lambda written: export._header(args, {}, "http", written, chain, {}, None))
        header, body = out.getvalue().split(b"\n", 1)
        metadata = json.loads(header)["history_export"]
        if metadata["stopped_at"] != marker or metadata["rows"] != len(expected):
            return False
        if body != b"".join(encoded(r) + b"\n" for r in expected):
            return False
    return True


def evaluate(get, *, application_start_id=None, program_run_id=None, max_rows=1024, prior=None):
    # A row's hash leaves out `wall_clock_regressed`: History may set it later
    # (a late predecessor proves the row's wall time uncertain), so the flagged
    # sequences are kept apart and may only go from false to true.
    checks, hashes, regressed = {}, {}, []
    result = {"checks": checks, "hashes": hashes, "regressed": regressed}

    def check(name, passed):
        checks[name] = "UNJUDGED" if passed is None else "PASS" if passed else "FAIL"

    try:
        if prior is not None:
            program = prior["program"]
            if ((application_start_id is not None and application_start_id != program["application_start_id"])
                    or (program_run_id is not None and program_run_id != program["program_run_id"])):
                raise InvalidEvidence("program_identity")
            application_start_id = program["application_start_id"]
            program_run_id = program["program_run_id"]
        if (not isinstance(application_start_id, str)
                or not re.fullmatch(r"[0-9a-f]{16}", application_start_id)
                or application_start_id == "0" * 16
                or type(program_run_id) is not int or not 1 <= program_run_id < (1 << 53)):
            raise InvalidEvidence("program_identity")
        result["program"] = {"application_start_id": application_start_id, "program_run_id": program_run_id}

        # The first export itself appends an audit record. Anchor summaries before it.
        # Keep the walk unfiltered for the global hash chain and retention
        # counters. Scope only the Program evidence to the selected run.
        summary = get(HISTORY, {"limit": 32})
        first = get(export.EXPORT_ROUTE, {"limit": 32})
        summaries = rows(get, HISTORY, summary, max_rows)
        chain = export.ChainCheck()
        pair = []
        reports = {}
        losses = attempts = count_rows = 0
        start = None
        complete = True
        matches = True
        details = True
        for row in rows(get, export.EXPORT_ROUTE, first, max_rows):
            if len(hashes) == max_rows:
                complete = False
                break
            seq, event = row["sequence"], row["event"]
            item = next(summaries, None)
            matches &= item is not None and item["sequence"] == seq and (
                item["application_start_id"] == row["application_start_id"]
                and item["event"]["event_id"] == event["event_id"]
                and item["event"]["event_type"] == event["event_type"])
            detail = get(f"{HISTORY}/{seq}", {})
            details &= detail["sequence"] == seq and encoded(detail["event"]) == encoded(event)
            if seq == 1 and row["chain_previous"] != export.CHAIN_START:
                raise InvalidEvidence("chain_origin")
            chain.observe(row)
            hashes[str(seq)] = hashlib.sha256(
                encoded({k: v for k, v in row.items() if k != "wall_clock_regressed"})).hexdigest()
            if row["wall_clock_regressed"] is True:
                regressed.append(str(seq))
            elif row["wall_clock_regressed"] is not False:
                raise InvalidEvidence("wall_clock_regressed")
            if len(pair) < 2:
                pair.append(row)
            kind = event["event_type"]
            if row["application_start_id"] == application_start_id:
                if kind == "program_node_attempt_finished":
                    attempts += event["payload"]["attempt"]["program_run_id"] == program_run_id
                elif kind == "program_node_counts" and event["payload"]["program_run_id"] == program_run_id:
                    totals = event["payload"]["totals"]
                    count_rows += totals["succeeded"] > 0 or totals["failed"] > 0
            if kind == "application_started" and start is None:
                start = row["application_start_id"]
            if kind == "previous_session_report":
                reports.setdefault(row["application_start_id"], (seq, event["payload"].get("shutdown")))
            if kind in {"historian_records_lost", "records_lost"}:
                payload = event["payload"]
                loss = payload.get("records_lost", payload)
                count = loss["lost_count"]
                if type(count) is not int or count <= 0:
                    raise InvalidEvidence("loss_marker")
                losses += count

        result.update(attempts=attempts, count_rows=count_rows)
        check("complete", True if complete and hashes else None)
        check("summaries", matches and (not complete or next(summaries, None) is None) if hashes else None)
        check("published_events", details if hashes else None)
        check("chain", not (chain.unchained or chain.own_mismatch_count or chain.link_mismatch_count)
              if hashes else None)
        check("jsonl_order_and_limits", cuts(pair) if len(pair) == 2 else None)
        retention = first["retention"]
        parts = retention["partitions"]
        pruned = sum(int(p["pruned_count"]) for p in parts)
        holes = chain.newest - chain.rows if complete and hashes else None
        known = retention["prior_pruning_known"] and not any(
            p.get("loss_counter_saturated") for p in parts)
        check("program_evidence", True if attempts or (count_rows and known and pruned == 0) else None)
        if prior is None:
            check("program_start", start == application_start_id if complete and start else None)
        check("retention", bool(parts) and holes == pruned and first["oldest_kept_sequence"] == chain.oldest
              if holes is not None and known else None)
        result.update(chain=chain.report(), start=start, pruned=pruned, holes=holes, lost_records=losses)
        if hashes:
            audit = get(HISTORY, {"after_sequence": chain.newest, "event_types": "history_exported", "limit": 32})
            ids = [r["sequence"] for r in audit["events"] if r["event"]["event_type"] == "history_exported"]
            check("audit", len(ids) == 1 and ids[0] > chain.newest and not audit["truncated"] if ids else None)
        if prior is not None:
            old = prior["hashes"]
            if not isinstance(prior.get("regressed"), list):
                raise InvalidEvidence("prior_regressed")
            flagged = set(prior["regressed"])
            shared = old.keys() & hashes.keys()
            removed = len(old) - len(shared)
            result["removed"] = removed
            if complete and prior["verdict"] == "PASS" and old and start and prior["start"]:
                filed, shutdown = reports.get(prior["start"], (0, None))
                ordered = start != prior["start"] and filed > prior["chain"]["newest_sequence"]
                # Only a report that says the previous session ended cleanly
                # supports a clean restart; "unknown" or no field cannot.
                clean = None if shutdown in (None, "unknown") else shutdown == "clean"
                check("restart", clean if ordered else False)
                # Same row, and a regression flag never cleared.
                now = set(regressed)
                check("retained_rows", all(old[k] == hashes[k] and (k not in flagged or k in now)
                                           for k in shared) if shared else None)
                check("pruning_delta", 0 <= removed <= pruned - prior["pruned"])
            else:
                check("restart", None)
    except HTTPError as error:
        result["http"] = error.code
        check("read", False)
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        check(str(error) if isinstance(error, InvalidEvidence) else type(error).__name__, False)
    result["verdict"] = next((v for v in ("FAIL", "UNJUDGED") if v in checks.values()), "PASS")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", default=export.DEFAULT_HEADLESS_API_URL)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--prior", type=Path)
    parser.add_argument("--application-start-id")
    parser.add_argument("--program-run-id", type=int)
    parser.add_argument("--max-rows", type=int, default=1024)
    args = parser.parse_args()
    if not 1 <= args.max_rows <= 10000:
        parser.error("--max-rows must be 1..10000")
    if args.prior is None and (args.application_start_id is None or args.program_run_id is None):
        parser.error("--application-start-id and --program-run-id are required without --prior")

    def get(path, params):
        url = args.base.rstrip("/") + path
        with urlopen(url + ("?" + urlencode(params) if params else "")) as response:
            return json.load(response)

    prior = json.loads(args.prior.read_text()) if args.prior else None
    args.out.mkdir(parents=True, exist_ok=False)
    result = evaluate(get, application_start_id=args.application_start_id,
                      program_run_id=args.program_run_id, max_rows=args.max_rows, prior=prior)
    text = "\n".join([f"History export {result['verdict']}",
                      f"Rows {len(result['hashes'])}, losses {result.get('lost_records')}, pruned {result.get('pruned')}",
                      *(f"{name} {value}" for name, value in result["checks"].items())]) + "\n"
    (args.out / "summary.txt").write_text(text)
    (args.out / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    print(text, end="")
    return 0 if result["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
