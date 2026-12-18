#!/usr/bin/env python3
"""Summarize the HMI panel check results.

Usage: python summarize.py [results_dir]      (default: ./results next to this script)
Reads results/*.jsonl, prints a Markdown summary and writes it to results/summary.md.
Send back results/summary.md and the results/*.jsonl files.
"""
import datetime
import json
import statistics
import sys
from collections import defaultdict
from pathlib import Path

FEATURES = ("asyncAwait", "fetch", "WebSocket", "EventSource", "cssGrid", "cssFlex", "pointerEvents",
            "localStorage", "requestAnimationFrame")


def load(d):
    recs = []
    for f in sorted(d.glob("*.jsonl")):
        client = f.name.rsplit("-", 3)[0]
        for line in f.read_text(encoding="utf-8", errors="replace").splitlines():
            try:
                r = json.loads(line)
            except ValueError:
                continue
            r["_client"] = client
            recs.append(r)
    recs.sort(key=lambda r: r.get("ts", 0))
    return recs


def yn(v):
    return "YES" if v else "NO"


def when(ts):
    return datetime.datetime.fromtimestamp(ts).strftime("%Y-%m-%d %H:%M:%S")


def step_of_query(q):
    for kv in (q or "").split("&"):
        if kv.startswith("step="):
            return kv[5:]
    return ""


def summarize(recs):
    out = ["# HMI panel check summary", ""]
    if not recs:
        return "\n".join(out + ["No results found."])
    clients = sorted({r["_client"] for r in recs})
    out.append("Clients: %s. Records: %d, from %s to %s." % (", ".join(clients), len(recs),
                                                           when(recs[0].get("ts", 0)), when(recs[-1].get("ts", 0))))
    out.append("")
    engines = [r for r in recs if r.get("kind") == "engine"]
    served = defaultdict(int)
    for r in recs:
        if r.get("kind") == "server_page_load":
            served[step_of_query(r.get("query"))] += 1

    out += ["## Answers", ""]
    for label, step in (("1. http works", "http"), ("2. https, self-signed, certificate NOT imported", "https-selfsigned"),
                        ("3. https, certificate imported", "https-imported"),
                        ("4. URL taken from a text tag works", "tag")):
        ok = [r for r in engines if r.get("step") == step]
        if ok:
            ans = "YES (page ran, scheme %s)" % ok[0].get("scheme")
        elif served.get(step):
            ans = "NO: the server delivered the page %d time(s) but its JavaScript did not report" % served[step]
        else:
            ans = "NO / not tested: the server saw no request for step '%s'" % step
        out.append("- %s: **%s**" % (label, ans))

    ws = {}
    for r in recs:
        if r.get("kind") in ("ws_summary", "ws_final"):
            ws[r["page"]] = r
    full = [r for r in ws.values() if r.get("target") and r["seconds"] >= 0.95 * r["target"]]
    clean = [r for r in full if r["reconnects"] == 0 and r["drops"] <= max(1, 0.01 * r["sent"])]
    reconnected = [r for r in ws.values() if r["reconnects"] > 0]
    ans = "YES" if clean else ("NO clean full run (see table)" if ws else "NOT RUN")
    out.append("- 5. WebSocket stable for the full duration (no reconnect, drops <= 1%%): **%s**" % ans)
    out.append("- 5b. WebSocket reconnected after a cut/restart: **%s**" % (
        "YES (%d run(s) with reconnects)" % len(reconnected) if reconnected else "no reconnect seen"))
    lds = {}
    for r in recs:
        if r.get("kind") in ("load_summary", "load_final"):
            lds[r["page"]] = r
    best = max(lds.values(), key=lambda r: r["seconds"], default=None)
    if best:
        out.append("- 6. Load test (%d values at 10 Hz): **%d s of %s s; fps %s; render lag avg %s ms max %s ms; "
                   "missed updates %s**" % (50, best["seconds"], best.get("target"), best["fps"], best["lag"].get("avg"),
                                            best["lag"].get("max"), best["gaps"]))
    else:
        out.append("- 6. Load test: **NOT RUN**")
    loads = [r for r in recs if r.get("kind") == "page_load"]
    if loads:
        out.append("- 7. Page loads seen: **%d** (localStorage counter reached %s). More than one load in a "
                   "continuous run means the page reloaded: see the timeline." % (len(loads), max(r.get("loads", 0) for r in loads)))
    kb = [r for r in recs if r.get("kind") == "kbd_manual"]
    if kb:
        out.append("- 8. On-screen keyboard opens for an <input>: **%s** (manual answer)" % yn(kb[-1].get("opened")))
    else:
        focus = any(r.get("kind") == "kbd_focus" for r in recs)
        out.append("- 8. On-screen keyboard: **no manual answer** (input focused: %s)" % yn(focus))

    out += ["", "## Engine", ""]
    seen = set()
    for r in engines:
        key = (r.get("step"), r.get("userAgent"), r.get("viewport"))
        if key in seen:
            continue
        seen.add(key)
        missing = [f for f in FEATURES if r.get(f) is False]
        out.append("- step '%s' (%s): UA `%s`, DPR %s, viewport %s, screen %s. Missing: %s" % (
            r.get("step"), r.get("scheme"), r.get("userAgent"), r.get("devicePixelRatio"), r.get("viewport"),
            r.get("screen"), ", ".join(missing) or "nothing"))

    if ws:
        out += ["", "## WebSocket runs", "", "| started page | step | seconds | RTT min/avg/p99/max ms | sent | drops | reconnects |",
                "|---|---|---|---|---|---|---|"]
        for p, r in ws.items():
            t = r["rtt"]
            out.append("| %s | %s | %s/%s | %s/%s/%s/%s | %s | %s | %s |" % (
                p, r.get("step"), r["seconds"], r.get("target"), t.get("min"), t.get("avg"), t.get("p99"),
                t.get("max"), r["sent"], r["drops"], r["reconnects"]))
    if lds:
        out += ["", "## Load runs", "", "| page | step | seconds | fps | lag avg/p99/max ms | interval avg/max ms | missed | heap MB |",
                "|---|---|---|---|---|---|---|---|"]
        for p, r in lds.items():
            lag, iv = r["lag"], r["interval"]
            heap = round(r["heapBytes"] / 1048576, 1) if r.get("heapBytes") else "n/a"
            out.append("| %s | %s | %s/%s | %s | %s/%s/%s | %s/%s | %s | %s |" % (
                p, r.get("step"), r["seconds"], r.get("target"), r["fps"], lag.get("avg"), lag.get("p99"),
                lag.get("max"), iv.get("avg"), iv.get("max"), r["gaps"], heap))

    taps = [r["downToClickMs"] for r in recs if r.get("kind") == "touch_tap"]
    counts = {k: sum(1 for r in recs if r.get("kind") == k)
              for k in ("touch_double_tap", "touch_long_press", "touch_scroll", "kbd_focus")}
    out += ["", "## Touch", "",
            "- taps: %d, press-to-click median %s ms, max %s ms" % (
                len(taps), statistics.median(taps) if taps else "n/a", max(taps) if taps else "n/a"),
            "- double taps: %(touch_double_tap)d, long presses: %(touch_long_press)d, scroll reports: %(touch_scroll)d, "
            "input focus events: %(kbd_focus)d" % counts]

    out += ["", "## Page-load timeline (reloads, screen changes, screensaver, restart)", "",
            "Gap = seconds between the last record of the previous page instance and this load. A short gap with "
            "an increased counter = the page was reloaded (for example on a screen change); a long gap = the "
            "panel or page was away.", "",
            "| time | step | scheme | load counter | gap s |", "|---|---|---|---|---|"]
    last_ts = None
    for r in recs:
        if r.get("kind") == "server_page_load":
            continue
        if r.get("kind") == "page_load":
            gap = "" if last_ts is None else "%.0f" % (r["ts"] - last_ts)
            out.append("| %s | %s | %s | %s | %s |" % (when(r["ts"]), r.get("step"), r.get("scheme"), r.get("loads"), gap))
        last_ts = r.get("ts", last_ts)
    # silent stretches inside a run
    gaps = []
    prev = None
    for r in recs:
        if r.get("kind") in ("server_page_load",) or "ts" not in r:
            continue
        if prev and r["ts"] - prev > 90:
            gaps.append((prev, r["ts"]))
        prev = r["ts"]
    if gaps:
        out += ["", "Silent stretches over 90 s (no record from the page; network cut, panel off or page stopped):", ""]
        out += ["- %s to %s (%.0f s)" % (when(a), when(b), b - a) for a, b in gaps]
    errs = [r for r in recs if r.get("kind") == "js_error"]
    if errs:
        out += ["", "## JavaScript errors", ""] + ["- %s line %s: %s" % (when(r["ts"]), r.get("line"), r.get("msg")) for r in errs[:20]]
    return "\n".join(out) + "\n"


def main():
    d = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent / "results"
    text = summarize(load(d))
    print(text)
    if d.exists():
        (d / "summary.md").write_text(text, encoding="utf-8")
        print("written: %s" % (d / "summary.md"))


if __name__ == "__main__":
    main()
