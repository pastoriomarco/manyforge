"""Results files of the latency suite (OD-441): one schema for the live
harness (latency_harness.py) and the engine's in-process figures
(program_engine_perf_reaction).

A results file is JSON:

  {"schema": "manyforge.latency_results.v1", "suite": ..., "release": ...,
   "machine": ..., "commit": ..., "condition": ...,
   "figures": {<figure>: {"unit": "ns", "n": int, "p50", "p95", "p99", "max",
                          "attempts": int, "failed": int,
                          "samples_ns": [int, ...]}}}

`n` counts the samples with a latency; `failed` the attempts on the product
path that gave none (refused, unknown, no effect within the arrival limit);
they rank as +inf, so a percentile that falls on them is None ("no figure").
Percentiles are nearest-rank over every attempt. The raw samples are kept so
that several files of one release on one machine (the A B B A order) merge
exactly.
"""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any, Iterable

SCHEMA = "manyforge.latency_results.v1"
QUANTILES = (("p50", 0.50), ("p95", 0.95), ("p99", 0.99))


def rank(sorted_values: list[float], q: float) -> float | None:
    """Nearest-rank quantile; None when it falls on a failed attempt (+inf)."""
    if not sorted_values:
        return None
    k = min(max(math.ceil(q * len(sorted_values)), 1), len(sorted_values))
    value = sorted_values[k - 1]
    return None if math.isinf(value) else value


def figure(samples_ns: Iterable[int], failed: int = 0) -> dict[str, Any]:
    samples = [int(s) for s in samples_ns]
    ranked = sorted([float(s) for s in samples] + [math.inf] * failed)
    out: dict[str, Any] = {"unit": "ns", "n": len(samples), "attempts": len(ranked),
                           "failed": failed}
    for name, q in QUANTILES:
        value = rank(ranked, q)
        out[name] = None if value is None else int(value)
    out["max"] = None if failed or not samples else max(samples)
    out["samples_ns"] = samples
    return out


def write(path: Path, *, suite: str, release: str, machine: str, commit: str,
          condition: str, figures: dict[str, dict[str, Any]], meta: dict[str, Any]) -> None:
    document = {"schema": SCHEMA, "suite": suite, "release": release, "machine": machine,
                "commit": commit, "condition": condition, "meta": meta, "figures": figures}
    path.write_text(json.dumps(document, indent=1, sort_keys=True) + "\n")


def load(path: Path) -> dict[str, Any]:
    document = json.loads(path.read_text())
    if document.get("schema") != SCHEMA:
        raise ValueError(f"{path}: not a {SCHEMA} file")
    return document


def merge(documents: list[dict[str, Any]]) -> dict[str, Any]:
    """Several files of one release on one machine and condition, merged."""
    first = documents[0]
    for other in documents[1:]:
        for key in ("release", "machine", "condition"):
            if other.get(key) != first.get(key):
                raise ValueError(f"cannot merge files of different {key}: "
                                 f"{first.get(key)!r} and {other.get(key)!r}")
    names = sorted({name for d in documents for name in d["figures"]})
    merged = {}
    for name in names:
        rows = [d["figures"][name] for d in documents if name in d["figures"]]
        merged[name] = figure([s for r in rows for s in r["samples_ns"]],
                              sum(int(r.get("failed", 0)) for r in rows))
    return {**first, "commit": ",".join(sorted({d["commit"] for d in documents})),
            "figures": merged}


def table(document: dict[str, Any]) -> str:
    """machine, commit, figure, n, p50/p95/p99/max in ms (one line each)."""
    def ms(value: Any) -> str:
        return "-" if value is None else f"{value / 1e6:.3f}"
    lines = [f"# {document['release']} on {document['machine']} at {document['commit']} "
             f"({document['condition']})",
             f"{'figure':34} {'n':>5} {'failed':>6} {'p50':>9} {'p95':>9} {'p99':>9} {'max':>9}  (ms)"]
    for name, row in sorted(document["figures"].items()):
        lines.append(f"{name:34} {row['n']:>5} {row.get('failed', 0):>6} {ms(row['p50']):>9} "
                     f"{ms(row['p95']):>9} {ms(row['p99']):>9} {ms(row['max']):>9}")
    return "\n".join(lines)


if __name__ == "__main__":
    import sys
    for argument in sys.argv[1:]:
        print(table(load(Path(argument))))
