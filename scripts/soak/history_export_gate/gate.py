"""Verify one quiet History export against the running cell's public read routes."""
from __future__ import annotations

import argparse
import hashlib
import io
import json
from pathlib import Path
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


def evaluate(get, *, max_rows=1024, prior=None):
    checks, hashes = {}, {}
    result = {"checks": checks, "hashes": hashes}

    def check(name, passed):
        checks[name] = "UNJUDGED" if passed is None else "PASS" if passed else "FAIL"

    try:
        # The first export itself appends an audit record. Anchor summaries before it.
        summary = get(HISTORY, {"limit": 32})
        first = get(export.EXPORT_ROUTE, {"limit": 32})
        summaries = rows(get, HISTORY, summary, max_rows)
        chain = export.ChainCheck()
        pair = []
        reports = {}
        losses = attempts = 0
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
            hashes[str(seq)] = hashlib.sha256(encoded(row)).hexdigest()
            if len(pair) < 2:
                pair.append(row)
            kind = event["event_type"]
            if kind == "program_node_attempt_finished":
                attempts += 1
            if kind == "application_started" and start is None:
                start = row["application_start_id"]
            if kind == "previous_session_report":
                reports.setdefault(row["application_start_id"], seq)
            if kind == "historian_records_lost":
                count = int(event["payload"]["lost_count"])
                if count <= 0:
                    raise InvalidEvidence("loss_marker")
                losses += count

        result["attempts"] = attempts
        check("program_evidence", True if attempts else None)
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
        check("retention", bool(parts) and holes == pruned and first["oldest_kept_sequence"] == chain.oldest
              if holes is not None and known else None)
        result.update(chain=chain.report(), start=start, pruned=pruned, holes=holes, lost_records=losses)
        if hashes:
            audit = get(HISTORY, {"after_sequence": chain.newest, "event_types": "history_exported", "limit": 32})
            ids = [r["sequence"] for r in audit["events"] if r["event"]["event_type"] == "history_exported"]
            check("audit", len(ids) == 1 and ids[0] > chain.newest and not audit["truncated"] if ids else None)
        if prior is not None:
            old = prior["hashes"]
            shared = old.keys() & hashes.keys()
            removed = len(old) - len(shared)
            result["removed"] = removed
            if complete and prior["verdict"] == "PASS" and old and start and prior["start"]:
                check("restart", start != prior["start"] and
                      reports.get(prior["start"], 0) > prior["chain"]["newest_sequence"])
                check("retained_rows", all(old[k] == hashes[k] for k in shared) if shared else None)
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
    parser.add_argument("--max-rows", type=int, default=1024)
    args = parser.parse_args()
    if not 1 <= args.max_rows <= 10000:
        parser.error("--max-rows must be 1..10000")

    def get(path, params):
        url = args.base.rstrip("/") + path
        with urlopen(url + ("?" + urlencode(params) if params else "")) as response:
            return json.load(response)

    prior = json.loads(args.prior.read_text()) if args.prior else None
    args.out.mkdir(parents=True, exist_ok=False)
    result = evaluate(get, max_rows=args.max_rows, prior=prior)
    text = "\n".join([f"History export {result['verdict']}",
                      f"Rows {len(result['hashes'])}, losses {result.get('lost_records')}, pruned {result.get('pruned')}",
                      *(f"{name} {value}" for name, value in result["checks"].items())]) + "\n"
    (args.out / "summary.txt").write_text(text)
    (args.out / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    print(text, end="")
    return 0 if result["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
